#!/bin/bash
# DLCVCAM RK3576 统一内核编译与打包脚本
# - 自动判断初次配置 / 增量编译
# - 统一产出单个 boot.img（同一套 Image + 同一份 dlcvcam-rk3576.dtb 同时兼容 IMX296 与 AR0521）
# - 若 DLCVCAM_BUILD_VERSION 对应提交与当前 HEAD 不同，则按当天日期自动递增编号
# - 生成整包 SHA-256 校验文件并验证 FIT 内嵌哈希
#
# 用法:
#   ./build_bootimg.sh              # 增量编译并打包统一 boot.img
#   ./build_bootimg.sh --force-config
#   ./build_bootimg.sh --no-bump
#   ./build_bootimg.sh -j4
#   ./build_bootimg.sh --clean-config

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "${SCRIPT_DIR}"

ARCH=arm64
CROSS_COMPILE=aarch64-linux-gnu-
DEFCONFIG=lubancat_linux_rk3576_defconfig
CUT_CONFIG=arch/arm64/configs/dlcvcam_rk3576_kernel_cut.config
DTB_DIR=arch/arm64/boot/dts/rockchip
DTB_NAME=dlcvcam-rk3576.dtb
BUILD_VERSION_FILE=DLCVCAM_BUILD_VERSION
KERNEL_VER_PREFIX="6.1.99"
JOBS="$(nproc 2>/dev/null || echo 8)"
FORCE_CONFIG=0
NO_BUMP=0
CLEAN_CONFIG=0

log()  { printf '\033[1;34m[%s]\033[0m %s\n' "$(date '+%H:%M:%S')" "$*"; }
ok()   { printf '\033[1;32m[%s]\033[0m %s\n' "$(date '+%H:%M:%S')" "$*"; }
warn() { printf '\033[1;33m[%s]\033[0m %s\n' "$(date '+%H:%M:%S')" "$*" >&2; }
die()  { printf '\033[1;31m[%s]\033[0m %s\n' "$(date '+%H:%M:%S')" "$*" >&2; exit 1; }

usage() {
	sed -n '2,14p' "$0" | sed 's/^# \?//'
	exit 0
}

while [[ $# -gt 0 ]]; do
	case "$1" in
		-h|--help) usage ;;
		--force-config) FORCE_CONFIG=1; shift ;;
		--clean-config) CLEAN_CONFIG=1; shift ;;
		--no-bump) NO_BUMP=1; shift ;;
		-j*)
			if [[ "$1" == "-j" ]]; then
				JOBS="${2:?-j 需要并行数}"
				shift 2
			else
				JOBS="${1#-j}"
				shift
			fi
			;;
		*)
			die "未知参数: $1 （见 --help）"
			;;
	esac
done

need_cmd() {
	command -v "$1" >/dev/null 2>&1 || die "缺少命令: $1"
}

need_cmd make
need_cmd lz4
need_cmd git
need_cmd "${CROSS_COMPILE}gcc"

# scripts/mkimg 首行调用 `env python`，在仅安装 python3 的环境自动补充临时链接
TMP_PYTHON_BIN=""
cleanup() {
	[[ -n "${TMP_PYTHON_BIN}" ]] && rm -rf "${TMP_PYTHON_BIN}"
}
trap cleanup EXIT
if ! command -v python >/dev/null 2>&1 && command -v python3 >/dev/null 2>&1; then
	TMP_PYTHON_BIN="$(mktemp -d)"
	ln -s "$(command -v python3)" "${TMP_PYTHON_BIN}/python"
	export PATH="${TMP_PYTHON_BIN}:${PATH}"
fi

bump_build_version_if_needed() {
	[[ -f "${BUILD_VERSION_FILE}" ]] || die "缺少 ${BUILD_VERSION_FILE}"

	local cur today cur_date cur_seq next
	cur="$(tr -d '[:space:]' < "${BUILD_VERSION_FILE}")"
	today="$(date +%Y%m%d)"

	if ! [[ "${cur}" =~ ^[0-9]{8}(0[1-9]|[1-9][0-9])$ ]]; then
		die "${BUILD_VERSION_FILE} 格式非法: '${cur}'（期望 YYYYMMDDNN，NN=01..99）"
	fi

	if (( NO_BUMP )); then
		log "跳过版本自动递增（--no-bump），使用: ${cur}" >&2
		echo "${cur}"
		return
	fi

	if ! git diff --quiet -- "${BUILD_VERSION_FILE}" 2>/dev/null; then
		log "${BUILD_VERSION_FILE} 在工作区已手动修改，沿用: ${cur}" >&2
		echo "${cur}"
		return
	fi

	local last_ver_commit head_commit
	last_ver_commit="$(git log -n 1 --format=%H -- "${BUILD_VERSION_FILE}" 2>/dev/null || true)"
	head_commit="$(git rev-parse HEAD 2>/dev/null || true)"

	if [[ -n "${last_ver_commit}" && "${last_ver_commit}" == "${head_commit}" ]]; then
		log "HEAD 与上次版本提交一致，沿用构建编号: ${cur}" >&2
		echo "${cur}"
		return
	fi

	cur_date="${cur:0:8}"
	cur_seq="${cur:8:2}"
	if [[ "${cur_date}" == "${today}" ]]; then
		local next_num=$(( 10#${cur_seq} + 1 ))
		(( next_num <= 99 )) || die "当天构建序号已达 99，请手动处理 ${BUILD_VERSION_FILE}"
		next="$(printf '%s%02d' "${today}" "${next_num}")"
	else
		next="${today}01"
	fi

	printf '%s\n' "${next}" > "${BUILD_VERSION_FILE}"
	log "更新 ${BUILD_VERSION_FILE}: ${cur} -> ${next}" >&2
	echo "${next}"
}

need_initial_config() {
	if (( CLEAN_CONFIG )); then
		rm -f .config .config.old
		return 0
	fi
	if (( FORCE_CONFIG )) || [[ ! -f .config ]]; then
		return 0
	fi
	if ! grep -q '^CONFIG_LOCALVERSION="-rk3576"$' .config 2>/dev/null; then
		warn ".config 不匹配 rk3576，重新初始化配置"
		return 0
	fi
	return 1
}

do_initial_config() {
	log "执行初次配置: ${DEFCONFIG} + ${CUT_CONFIG}"
	make ARCH="${ARCH}" CROSS_COMPILE="${CROSS_COMPILE}" "${DEFCONFIG}"
	./scripts/kconfig/merge_config.sh -m .config "${CUT_CONFIG}"
	make ARCH="${ARCH}" CROSS_COMPILE="${CROSS_COMPILE}" olddefconfig
	ok "内核配置完成"
}

ensure_sensor_config() {
	[[ -f .config ]] || die "缺少 .config"
	if grep -q '^CONFIG_VIDEO_IMX296=y$' .config && grep -q '^CONFIG_VIDEO_AR0521=y$' .config; then
		log "确认 .config 已同时启用 IMX296 与 AR0521 驱动"
		return
	fi
	log ".config 未同时启用 IMX296 与 AR0521，合并裁剪配置并更新"
	./scripts/kconfig/merge_config.sh -m .config "${CUT_CONFIG}"
	make ARCH="${ARCH}" CROSS_COMPILE="${CROSS_COMPILE}" olddefconfig
	grep -q '^CONFIG_VIDEO_IMX296=y$' .config || die "缺少 CONFIG_VIDEO_IMX296=y"
	grep -q '^CONFIG_VIDEO_AR0521=y$' .config || die "缺少 CONFIG_VIDEO_AR0521=y"
	ok "双传感器驱动配置已补齐"
}

do_build() {
	log "编译 Image / dtbs / modules （-j${JOBS}）..."
	make ARCH="${ARCH}" CROSS_COMPILE="${CROSS_COMPILE}" \
		Image dtbs modules -j"${JOBS}"
	log "压缩 Image -> Image.lz4 ..."
	lz4 -f arch/arm64/boot/Image arch/arm64/boot/Image.lz4
}

verify_build_outputs() {
	grep -q '^CONFIG_VIDEO_IMX296=y$' .config || die "编译后缺少 CONFIG_VIDEO_IMX296=y"
	grep -q '^CONFIG_VIDEO_AR0521=y$' .config || die "编译后缺少 CONFIG_VIDEO_AR0521=y"
	[[ -f arch/arm64/boot/Image.lz4 ]] || die "缺少 arch/arm64/boot/Image.lz4"
	[[ -f "${DTB_DIR}/${DTB_NAME}" ]] || die "缺少设备树: ${DTB_DIR}/${DTB_NAME}"
	ok "打包前校验通过：统一内核（IMX296 + AR0521）与 ${DTB_NAME}"
}

is_worktree_dirty_except_build_version() {
	local line path
	while IFS= read -r line; do
		[[ -z "${line}" ]] && continue
		path="${line:3}"
		path="${path#\"}"
		path="${path%\"}"
		if [[ "${path}" == *" -> "* ]]; then
			path="${path##* -> }"
		fi
		case "${path}" in
			"${BUILD_VERSION_FILE}") continue ;;
			boot.img|resource.img|zboot.img|out|out/*) continue ;;
			boot.img.sha256|boot-rk3576-*.img|boot-rk3576-*.img.sha256) continue ;;
			arch/arm64/boot/Image|arch/arm64/boot/Image.lz4) continue ;;
			.config|.config.old) continue ;;
		esac
		return 0
	done < <(git status --porcelain --untracked-files=no 2>/dev/null || true)
	return 1
}

write_bootimg_sha256_sidecar() {
	local img="$1"
	local verify_py="${SCRIPT_DIR}/scripts/dlcvcam_verify_bootimg.py"
	[[ -f "${img}" ]] || die "缺少 ${img}"

	if [[ -f "${verify_py}" ]] && command -v python3 >/dev/null 2>&1; then
		python3 "${verify_py}" gen-sidecar "${img}" || die "生成 .sha256 失败: ${img}"
		python3 "${verify_py}" verify "${img}" --require-sidecar || die "打包后校验失败: ${img}"
		return
	fi

	need_cmd sha256sum
	sha256sum "${img}" | awk -v n="$(basename "${img}")" '{print $1 "  " n}' > "${img}.sha256"
}

package_unified_image() {
	local build_ver short_sha out_name kernelrelease build_id git_desc
	build_ver="$(tr -d '[:space:]' < "${BUILD_VERSION_FILE}")"
	short_sha="$(git rev-parse --short=8 HEAD)"
	if is_worktree_dirty_except_build_version; then
		short_sha="${short_sha}-dirty"
	fi
	out_name="boot-rk3576-${KERNEL_VER_PREFIX}-${build_ver}-${short_sha}.img"

	log "打包统一 boot.img （DTB=${DTB_NAME}，自动兼容 IMX296 与 AR0521）..."
	BOOT_ITS=boot.its ./scripts/mkimg --dtb "${DTB_NAME}"
	[[ -f boot.img ]] || die "未生成 boot.img"

	if command -v mkimage >/dev/null 2>&1; then
		mkimage -l boot.img || true
	fi

	cp -f boot.img "${out_name}"
	write_bootimg_sha256_sidecar "${out_name}"
	write_bootimg_sha256_sidecar "boot.img"

	kernelrelease="$(make -s ARCH="${ARCH}" kernelrelease 2>/dev/null || true)"
	build_id="$(make -s ARCH="${ARCH}" dlcvcam-build-version 2>/dev/null || echo "${BUILD_VERSION_FILE}")"
	git_desc="$(git rev-parse --short HEAD) ($(git rev-parse --abbrev-ref HEAD))"

	ok "完成"
	echo
	echo "  kernelrelease   : ${kernelrelease:-n/a}"
	echo "  build version   : ${build_id}"
	echo "  git             : ${git_desc}"
	echo "  统一交付镜像    : ${out_name}  ($(ls -lh "${out_name}" | awk '{print $5}'))"
	echo "  整包校验        : ${out_name}.sha256"
	echo "  boot.img        : 根目录默认副本（同时兼容 IMX296 与 AR0521）"
}

log "工作目录: ${SCRIPT_DIR}"
log "交叉编译: ${CROSS_COMPILE}gcc ($(${CROSS_COMPILE}gcc -dumpmachine 2>/dev/null || echo '?'))"

BUILD_VER="$(bump_build_version_if_needed)"
log "本次 KBUILD_BUILD_VERSION / DLCVCAM_BUILD_VERSION = ${BUILD_VER}"

if need_initial_config; then
	do_initial_config
else
	log "检测到已有 .config，走增量编译"
fi

ensure_sensor_config
do_build
verify_build_outputs
package_unified_image
