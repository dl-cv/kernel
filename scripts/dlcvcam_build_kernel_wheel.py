#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""将 RK3576 boot FIT 镜像打包为标准 dlcvcam-kernel wheel，或校验已有内核 wheel。"""

from __future__ import annotations

import argparse
import base64
from email.parser import Parser
import hashlib
import hmac
import json
from pathlib import Path
import re
import struct
import subprocess
import sys
import time
import zipfile
from typing import Any, Dict, Optional

sys.path.insert(0, str(Path(__file__).resolve().parent))
import dlcvcam_verify_bootimg as vb  # noqa: E402

PKG_NAME = "dlcvcam-kernel"
MOD_NAME = "dlcvcam_kernel"
WHEEL_TAG = "py3-none-linux_aarch64"
MANIFEST_MEMBER = f"{MOD_NAME}/manifest.json"
IMAGE_MEMBER = f"{MOD_NAME}/boot.img"

LINUX_BANNER_RE = re.compile(rb"Linux version (\S+).*?\s#(\S+)\s")
DELIVERY_RE = re.compile(r"boot-rk3576-(\d+\.\d+\.\d+)-(\d{10})-([0-9a-f]{7,12})(?:-dirty)?\.img$", re.I)
PEP440_RE = re.compile(r"^(?:\d+!)?\d+(?:\.\d+)*(?:(?:a|b|rc)\d+)?(?:\.post\d+)?(?:\.dev\d+)?$")


def _norm_version(version: str) -> str:
    raw = (version or "").strip()
    if not raw:
        raise ValueError("版本号不能为空")
    try:
        from packaging.version import Version
        return str(Version(raw))
    except ImportError:
        if not PEP440_RE.fullmatch(raw):
            raise ValueError(f"版本号不符合 PEP 440 规范: {raw}")
        return raw


def _auto_version(build_number: str) -> str:
    if not re.fullmatch(r"\d{10}", build_number) or int(build_number[8:10]) < 1:
        raise ValueError(f"无法从构建号推导版本号: {build_number}")
    return f"{int(build_number[:4])}.{int(build_number[4:6])}.{int(build_number[6:8])}.{int(build_number[8:10]) - 1}"


def _b64_sha256(digest: bytes) -> str:
    return base64.urlsafe_b64encode(digest).rstrip(b"=").decode("ascii")


def _inspect_fit_boot(data: bytes, filename: str) -> Dict[str, Any]:
    if len(data) < 1024 * 1024:
        raise ValueError(f"镜像过小（{len(data)} bytes），不是有效的 FIT boot 镜像")
    fit_ok, messages, _ = vb.verify_fit_hashes(data)
    if not fit_ok:
        raise ValueError("FIT 内嵌 hash 校验失败: " + "; ".join(messages))

    totalsize = struct.unpack_from(">I", data, 4)[0]
    images = vb.collect_fit_images(vb.parse_fdt_tree(data, 0))
    kernel_img = next((i for i in images if str(i.get("name") or "").lower() == "kernel"), None)
    if kernel_img is None or not any(str(i.get("name") or "").lower() == "fdt" for i in images):
        raise ValueError("FIT 镜像缺少 kernel 或 fdt 节点")

    kblob = vb.resolve_image_blob(data, kernel_img, totalsize)
    comp = str(kernel_img.get("compression") or "").lower()
    if "lz4" in comp:
        kblob = subprocess.run(["lz4", "-dc"], input=kblob, capture_output=True, check=True).stdout
    elif comp not in ("", "uncompressed", "none"):
        raise ValueError(f"不支持的内核压缩格式: {comp}")

    matches = [
        (m.group(1).decode("ascii", "replace"), m.group(2).decode("ascii", "replace"))
        for m in LINUX_BANNER_RE.finditer(kblob)
    ]
    release, build_number = max(
        matches,
        key=lambda item: 2 if re.fullmatch(r"20\d{6,}", item[1]) else (1 if item[1].isdigit() else 0),
        default=("", ""),
    )
    if not release or not build_number or "rk3576" not in release.lower():
        raise ValueError(f"无效的 RK3576 内核版本信息: release={release!r}, build={build_number!r}")

    git_commit = ""
    dm = DELIVERY_RE.search(filename)
    if dm:
        if dm.group(1) not in release or dm.group(2) != build_number:
            raise ValueError(f"文件名与镜像内版本不一致: {filename} vs {release} #{build_number}")
        git_commit = dm.group(3).lower()

    return {
        "digest": hashlib.sha256(data).digest(),
        "size": len(data),
        "kernel_release": release,
        "build_number": build_number,
        "git_commit": git_commit,
    }


def build_kernel_wheel(
    *, image_path: Path, version: str = "", output_dir: Path = Path("dist"), git_commit: str = ""
) -> Path:
    data = image_path.read_bytes()
    info = _inspect_fit_boot(data, image_path.name)
    norm_ver = _norm_version(version or _auto_version(info["build_number"]))
    resolved_git = (git_commit or info["git_commit"]).strip()

    manifest = {
        "schema_version": 1,
        "package_name": PKG_NAME,
        "package_version": norm_ver,
        "platform": "rk3576",
        "image_file": IMAGE_MEMBER,
        "image_filename": image_path.name,
        "image_sha256": info["digest"].hex(),
        "image_size": info["size"],
        "kernel_release": info["kernel_release"],
        "build_number": info["build_number"],
        "git_commit": resolved_git,
        "created_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }

    dist_info = f"{MOD_NAME}-{norm_ver}.dist-info"
    files = {
        MANIFEST_MEMBER: (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8"),
        f"{dist_info}/METADATA": (
            f"Metadata-Version: 2.1\nName: {PKG_NAME}\nVersion: {norm_ver}\n"
            "Summary: DLCVCAM RK3576 Linux kernel boot FIT package\n"
        ).encode("utf-8"),
        f"{dist_info}/WHEEL": (
            f"Wheel-Version: 1.0\nGenerator: dlcvcam-build-kernel-wheel\nRoot-Is-Purelib: false\nTag: {WHEEL_TAG}\n"
        ).encode("utf-8"),
    }
    records = [f"{name},sha256={_b64_sha256(hashlib.sha256(raw).digest())},{len(raw)}" for name, raw in files.items()]
    records.append(f"{IMAGE_MEMBER},sha256={_b64_sha256(info['digest'])},{info['size']}")
    records.append(f"{dist_info}/RECORD,,")
    files[f"{dist_info}/RECORD"] = ("\n".join(records) + "\n").encode("utf-8")

    output_dir.mkdir(parents=True, exist_ok=True)
    wheel_path = output_dir / f"{MOD_NAME}-{norm_ver}-{WHEEL_TAG}.whl"
    tmp_path = output_dir / f".tmp_{wheel_path.name}"
    try:
        with zipfile.ZipFile(tmp_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            for name, raw in files.items():
                zf.writestr(name, raw)
            zf.writestr(IMAGE_MEMBER, data)
        tmp_path.replace(wheel_path)
    finally:
        tmp_path.unlink(missing_ok=True)
    return wheel_path


def verify_kernel_wheel(wheel_path: Path) -> Dict[str, Any]:
    if not zipfile.is_zipfile(wheel_path):
        raise ValueError(f"不是有效的 .whl 文件: {wheel_path}")
    with zipfile.ZipFile(wheel_path, "r") as zf:
        meta_name = next((n for n in zf.namelist() if n.endswith(".dist-info/METADATA")), None)
        if not meta_name or MANIFEST_MEMBER not in zf.namelist():
            raise ValueError("wheel 缺少 METADATA 或 manifest.json")
        meta = Parser().parsestr(zf.read(meta_name).decode("utf-8", errors="replace"))
        manifest = json.loads(zf.read(MANIFEST_MEMBER).decode("utf-8"))
        pkg_name = re.sub(r"[-_.]+", "-", (meta.get("Name") or "").strip()).lower()
        pkg_ver = (meta.get("Version") or "").strip()
        if pkg_name != PKG_NAME or str(manifest.get("package_version") or "") != pkg_ver:
            raise ValueError(f"wheel 元数据与 manifest 不一致: {pkg_name} {pkg_ver}")
        if manifest.get("schema_version") != 1 or manifest.get("platform") != "rk3576":
            raise ValueError("manifest schema_version 或 platform 无效")
        boot_bytes = zf.read(str(manifest.get("image_file") or ""))
        actual_sha = hashlib.sha256(boot_bytes).hexdigest()
        if not hmac.compare_digest(actual_sha, str(manifest.get("image_sha256") or "").lower()):
            raise ValueError("boot.img SHA256 与 manifest 不一致")
        fit_ok, messages, _ = vb.verify_fit_hashes(boot_bytes)
        if not fit_ok:
            raise ValueError("FIT 校验失败: " + "; ".join(messages))
        return manifest


def main(argv: Optional[list[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="构建或校验 dlcvcam-kernel wheel 包")
    parser.add_argument("--image", help="输入 RK3576 boot FIT 镜像路径")
    parser.add_argument("--version", default="", help="PEP 440 版本号（省略时按构建号自动推导）")
    parser.add_argument("--output-dir", default="dist", help="wheel 输出目录，默认 dist")
    parser.add_argument("--git-commit", default="", help="可选内核 Git 短哈希")
    parser.add_argument("--verify", help="仅校验已有 dlcvcam_kernel-*.whl 路径")
    args = parser.parse_args(argv)

    if args.verify:
        m = verify_kernel_wheel(Path(args.verify))
        print(f"OK: {args.verify} ({m['package_version']}, {m['kernel_release']} #{m['build_number']})")
        return 0
    if not args.image:
        parser.error("打包模式必须提供 --image，或使用 --verify <whl>")
    print(build_kernel_wheel(
        image_path=Path(args.image),
        version=args.version,
        output_dir=Path(args.output_dir),
        git_commit=args.git_commit,
    ))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
