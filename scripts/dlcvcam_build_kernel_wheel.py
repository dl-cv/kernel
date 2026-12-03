#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""将 RK3576 boot FIT 镜像打包为标准 dlcvcam-kernel wheel，或校验已有内核 wheel。

用法:
    python3 scripts/dlcvcam_build_kernel_wheel.py --image boot.img --version 2026.12.3.0
    python3 scripts/dlcvcam_build_kernel_wheel.py --verify dist/dlcvcam_kernel-2026.12.3.0-py3-none-linux_aarch64.whl
"""

from __future__ import annotations

import argparse
import base64
import ctypes
import ctypes.util
from email.parser import Parser
import hashlib
import hmac
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import zipfile
from typing import Any, Dict, List, Optional, Tuple

SCRIPT_DIR = Path(__file__).resolve().parent
if str(SCRIPT_DIR) not in sys.path:
    sys.path.insert(0, str(SCRIPT_DIR))

import dlcvcam_verify_bootimg as vb  # noqa: E402


KERNEL_PACKAGE_NAME = "dlcvcam-kernel"
KERNEL_MODULE_NAME = "dlcvcam_kernel"
KERNEL_WHEEL_TAG = "py3-none-linux_aarch64"
KERNEL_PLATFORM = "rk3576"
KERNEL_MANIFEST_MEMBER = "dlcvcam_kernel/manifest.json"
KERNEL_IMAGE_MEMBER = "dlcvcam_kernel/boot.img"

MIN_IMAGE_BYTES = 1024 * 1024
FIT_TRAILING_SLACK_BYTES = 4096
IO_CHUNK_BYTES = 4 * 1024 * 1024

LINUX_BANNER_RE = re.compile(rb"Linux version [ -~]{1,1024}")
LINUX_BANNER_FIELDS_RE = re.compile(
    r"^Linux version\s+(?P<release>\S+).*?\s#(?P<build_number>\S+)\s"
)
DELIVERY_NAME_RE = re.compile(
    r"(?:^|[^A-Za-z0-9_])boot-rk3576-(?P<kver>\d+\.\d+\.\d+)-(?P<build>\d{10})-(?P<git>[0-9a-f]{7,12})(?:-dirty)?\.img$",
    re.IGNORECASE,
)
PEP440_FALLBACK_RE = re.compile(
    r"^(?:\d+!)?\d+(?:\.\d+)*(?:(?:a|b|rc)\d+)?(?:\.post\d+)?(?:\.dev\d+)?$"
)
GIT_SHA_RE = re.compile(r"^[0-9a-f]{7,40}(?:-dirty)?$", re.IGNORECASE)


def cstr(val: bytes) -> str:
    return val.split(b"\x00", 1)[0].decode("ascii", "replace")


def u32be(val: bytes) -> Optional[int]:
    if len(val) != 4:
        return None
    return struct.unpack(">I", val)[0]


def normalize_pep440_version(version: str) -> str:
    raw = (version or "").strip()
    if not raw:
        raise ValueError("版本号不能为空")
    try:
        from packaging.version import Version

        return str(Version(raw))
    except ImportError:
        if not PEP440_FALLBACK_RE.fullmatch(raw):
            raise ValueError(f"版本号不符合 PEP 440 规范: {raw}")
        return raw
    except Exception as exc:
        raise ValueError(f"版本号不符合 PEP 440 规范: {raw} ({exc})") from exc


def default_version_from_build_number(build_number: str) -> str:
    """将 YYYYMMDDNN 构建号转换为 YYYY.M.D.P 四段式版本（NN 从 01 起对应 P=0 起）。"""
    raw = (build_number or "").strip()
    if not re.fullmatch(r"\d{10}", raw):
        raise ValueError(f"无法从非 10 位构建号自动推导版本号: {raw}")
    year = int(raw[0:4])
    month = int(raw[4:6])
    day = int(raw[6:8])
    seq = int(raw[8:10])
    if seq < 1:
        raise ValueError(f"构建号序号无效: {raw}")
    return f"{year}.{month}.{day}.{seq - 1}"


def banner_build_score(build_number: str) -> int:
    build = (build_number or "").strip()
    if not build:
        return 0
    if build.upper() in {"SMP", "PREEMPT", "PREEMPT_RT", "MODVERSIONS"}:
        return 0
    if re.fullmatch(r"20\d{6,}", build):
        return 100
    if re.fullmatch(r"\d+", build):
        return 10 + min(len(build), 10)
    return 5


def extract_linux_banner_info(data: bytes) -> Dict[str, str]:
    best: Dict[str, str] = {}
    best_score = -1
    for match in LINUX_BANNER_RE.finditer(data or b""):
        banner = match.group(0).decode("utf-8", errors="replace").strip()
        fields = LINUX_BANNER_FIELDS_RE.search(banner)
        if not fields:
            if not best:
                best = {"version": banner}
            continue
        release = fields.group("release")
        build_number = fields.group("build_number")
        score = banner_build_score(build_number)
        if score > best_score or (score == best_score and not best.get("build_number")):
            best_score = score
            best = {
                "version": banner,
                "release": release,
                "build_number": build_number if score > 0 else "",
            }
    return best


def decompress_lz4_frame(compressed: bytes) -> bytes:
    lib_name = ctypes.util.find_library("lz4") or ("liblz4.so.1" if sys.platform.startswith("linux") else "")
    if lib_name:
        try:
            lib = ctypes.CDLL(lib_name)
            size_t = ctypes.c_size_t
            lib.LZ4F_createDecompressionContext.argtypes = [ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint]
            lib.LZ4F_createDecompressionContext.restype = size_t
            lib.LZ4F_decompress.argtypes = [
                ctypes.c_void_p,
                ctypes.c_void_p,
                ctypes.POINTER(size_t),
                ctypes.c_void_p,
                ctypes.POINTER(size_t),
                ctypes.c_void_p,
            ]
            lib.LZ4F_decompress.restype = size_t
            lib.LZ4F_freeDecompressionContext.argtypes = [ctypes.c_void_p]
            lib.LZ4F_freeDecompressionContext.restype = size_t
            lib.LZ4F_isError.argtypes = [size_t]
            lib.LZ4F_isError.restype = ctypes.c_uint

            ctx = ctypes.c_void_p()
            code = lib.LZ4F_createDecompressionContext(ctypes.byref(ctx), 100)
            if not lib.LZ4F_isError(code):
                chunks: List[bytes] = []
                pos = 0
                try:
                    while pos < len(compressed):
                        rem = compressed[pos:]
                        src_buf = ctypes.create_string_buffer(rem)
                        src_sz = size_t(len(rem))
                        dst_buf = ctypes.create_string_buffer(IO_CHUNK_BYTES)
                        dst_sz = size_t(len(dst_buf))
                        hint = lib.LZ4F_decompress(
                            ctx,
                            dst_buf,
                            ctypes.byref(dst_sz),
                            src_buf,
                            ctypes.byref(src_sz),
                            None,
                        )
                        if lib.LZ4F_isError(hint):
                            raise RuntimeError("LZ4F_decompress failed")
                        pos += src_sz.value
                        if dst_sz.value:
                            chunks.append(dst_buf.raw[: dst_sz.value])
                        if hint == 0:
                            return b"".join(chunks)
                        if src_sz.value == 0 and dst_sz.value == 0:
                            break
                finally:
                    lib.LZ4F_freeDecompressionContext(ctx)
        except Exception:
            pass

    lz4_bin = shutil.which("lz4")
    if lz4_bin:
        cp = subprocess.run(
            [lz4_bin, "-dc"],
            input=compressed,
            capture_output=True,
            check=False,
            timeout=60,
        )
        if cp.returncode == 0 and cp.stdout:
            return cp.stdout

    raise ValueError("无法解压 LZ4 kernel payload（缺少 liblz4 与 lz4 命令）")


def resolve_image_ref(
    raw: bytes, images: List[Dict[str, Any]], ph_to_img: Dict[int, Dict[str, Any]]
) -> Optional[Dict[str, Any]]:
    ph = u32be(raw) if len(raw) == 4 else None
    if ph is not None and ph in ph_to_img:
        return ph_to_img[ph]
    name = cstr(raw)
    if name:
        for img in images:
            if str(img.get("name") or "") == name:
                return img
    return None


def verify_fit_configurations(
    props: Dict[str, Dict[str, bytes]], images: List[Dict[str, Any]]
) -> Dict[str, Any]:
    conf_parent = props.get("/configurations")
    if conf_parent is None:
        return {"policy": "skipped"}
    configs: List[Dict[str, Any]] = []
    for path in props:
        if not path.startswith("/configurations/"):
            continue
        rest = path[len("/configurations/") :]
        if not rest or "/" in rest:
            continue
        configs.append({"name": rest, "props": props[path]})
    if not configs:
        return {"policy": "skipped"}

    default_raw = conf_parent.get("default")
    default_name = cstr(default_raw).strip() if default_raw is not None else ""
    chosen = next((c for c in configs if c["name"] == default_name), None) if default_name else None
    if chosen is None:
        chosen = configs[0]

    ph_to_img: Dict[int, Dict[str, Any]] = {}
    for img in images:
        p = props.get(img["path"], {})
        ph = u32be(p["phandle"]) if "phandle" in p else None
        if ph is not None:
            ph_to_img[ph] = img

    kernel_raw = chosen["props"].get("kernel")
    fdt_raw = chosen["props"].get("fdt")
    kimg = resolve_image_ref(kernel_raw, images, ph_to_img) if kernel_raw is not None else None
    fimg = resolve_image_ref(fdt_raw, images, ph_to_img) if fdt_raw is not None else None

    if kernel_raw is None or kimg is None:
        raise ValueError(f"FIT 默认配置 {chosen['name']} 的 kernel 引用无法解析")
    if fdt_raw is None or fimg is None:
        raise ValueError(f"FIT 默认配置 {chosen['name']} 的 fdt 引用无法解析")
    if str(kimg.get("name") or "").lower() != "kernel":
        raise ValueError(f"FIT 默认配置引用的 kernel 节点 '{kimg.get('name')}' 不是 'kernel'")

    return {
        "policy": "checked",
        "default_config": chosen["name"],
        "kernel_image": kimg.get("name"),
        "fdt_image": fimg.get("name"),
    }


def verify_fit_boot_image(image_path: Path, *, min_image_bytes: int = MIN_IMAGE_BYTES) -> Dict[str, Any]:
    if not image_path.is_file():
        raise ValueError(f"镜像文件不存在: {image_path}")
    file_size = image_path.stat().st_size
    if file_size < min_image_bytes:
        raise ValueError(f"镜像过小（{file_size} bytes），不是有效的 boot FIT 镜像")

    data = image_path.read_bytes()
    try:
        fit_ok, messages, _details = vb.verify_fit_hashes(data)
    except vb.VerifyError as exc:
        raise ValueError(str(exc)) from exc
    if not fit_ok:
        raise ValueError("FIT 内嵌 hash 校验失败: " + "; ".join(messages))

    totalsize = struct.unpack_from(">I", data, 4)[0]
    props = vb.parse_fdt_tree(data, 0)
    images = vb.collect_fit_images(props)
    config_info = verify_fit_configurations(props, images)

    kernel_img = next(
        (img for img in images if str(img.get("name") or "").lower() == "kernel"),
        None,
    )
    fdt_img = next(
        (img for img in images if str(img.get("name") or "").lower() == "fdt"),
        None,
    )
    if kernel_img is None or fdt_img is None:
        raise ValueError("FIT 镜像缺少 kernel 或 fdt 节点")

    payload_end = totalsize
    for img in images:
        if "inline_data" in img:
            continue
        size = img.get("data_size") or 0
        pos = img.get("data_position")
        if pos is None and img.get("data_offset") is not None:
            pos = totalsize + int(img["data_offset"])
        if pos is not None and size:
            payload_end = max(payload_end, int(pos) + int(size))
    trailing = file_size - payload_end
    if trailing < 0 or trailing > FIT_TRAILING_SLACK_BYTES:
        raise ValueError(
            f"镜像尾部存在多余数据: file_size={file_size}, payload_end={payload_end}, trailing={trailing}"
        )

    if b"rk3576" not in data.lower():
        raise ValueError("FIT 镜像中未找到 RK3576 平台标识")

    kprops = props.get(kernel_img["path"], {})
    arch = cstr(kprops["arch"]).lower() if "arch" in kprops else ""
    if arch and arch not in ("aarch64", "arm64"):
        raise ValueError(f"FIT kernel 架构不是 AArch64: {arch}")

    try:
        kblob = vb.resolve_image_blob(data, kernel_img, totalsize)
    except vb.VerifyError as exc:
        raise ValueError(str(exc)) from exc

    comp = str(kernel_img.get("compression") or "").lower()
    if "lz4" in comp:
        banner_info = extract_linux_banner_info(decompress_lz4_frame(kblob))
    elif comp in ("", "uncompressed", "none"):
        banner_info = extract_linux_banner_info(kblob)
    else:
        raise ValueError(f"暂不支持解析 {comp} kernel")

    release = str(banner_info.get("release") or "")
    build_number = str(banner_info.get("build_number") or "")
    if not release or not build_number:
        raise ValueError("无法从 kernel payload 解析 Linux release 或 build_number")
    if "rk3576" not in release.lower():
        raise ValueError(f"候选内核版本不是 RK3576: {release}")

    delivery_match = DELIVERY_NAME_RE.search(image_path.name)
    git_commit = ""
    if delivery_match:
        kver = delivery_match.group("kver")
        build = delivery_match.group("build")
        git_commit = delivery_match.group("git").lower()
        if kver not in release:
            raise ValueError(f"文件名内核版本与镜像内容不一致: {kver} vs {release}")
        if build != build_number:
            raise ValueError(f"文件名构建号与镜像内容不一致: {build} vs {build_number}")

    return {
        "image_size": file_size,
        "image_sha256": hashlib.sha256(data).hexdigest(),
        "kernel_release": release,
        "build_number": build_number,
        "banner": str(banner_info.get("version") or ""),
        "git_commit": git_commit,
        "config_verified": config_info,
    }


def record_hash_entry(member_path: str, data: bytes) -> str:
    digest = hashlib.sha256(data).digest()
    b64 = base64.urlsafe_b64encode(digest).rstrip(b"=").decode("ascii")
    return f"{member_path},sha256={b64},{len(data)}"


def build_kernel_wheel(
    *,
    image_path: Path,
    version: str = "",
    output_dir: Path = Path("dist"),
    git_commit: str = "",
    image_filename: str = "",
    min_image_bytes: int = MIN_IMAGE_BYTES,
) -> Tuple[Path, Dict[str, Any]]:
    fit_info = verify_fit_boot_image(image_path, min_image_bytes=min_image_bytes)
    raw_version = (version or "").strip() or default_version_from_build_number(
        fit_info["build_number"]
    )
    norm_version = normalize_pep440_version(raw_version)

    resolved_git = (git_commit or fit_info.get("git_commit") or "").strip()
    if resolved_git and not GIT_SHA_RE.fullmatch(resolved_git):
        raise ValueError(f"git_commit 格式无效: {resolved_git}")

    resolved_filename = Path(image_filename or image_path.name).name
    if not resolved_filename.lower().endswith(".img"):
        raise ValueError(f"image_filename 必须以 .img 结尾: {resolved_filename}")

    manifest: Dict[str, Any] = {
        "schema_version": 1,
        "package_name": KERNEL_PACKAGE_NAME,
        "package_version": norm_version,
        "platform": KERNEL_PLATFORM,
        "image_file": KERNEL_IMAGE_MEMBER,
        "image_filename": resolved_filename,
        "image_sha256": fit_info["image_sha256"],
        "image_size": fit_info["image_size"],
        "kernel_release": fit_info["kernel_release"],
        "build_number": fit_info["build_number"],
        "git_commit": resolved_git,
        "created_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }

    dist_info = f"{KERNEL_MODULE_NAME}-{norm_version}.dist-info"
    init_bytes = (
        "# -*- coding: utf-8 -*-\n"
        '"""DLCVCAM RK3576 kernel boot FIT package."""\n\n'
        "import json\n"
        "from pathlib import Path\n\n"
        f'__version__ = "{norm_version}"\n\n\n'
        "def load_manifest() -> dict:\n"
        '    path = Path(__file__).resolve().parent / "manifest.json"\n'
        '    return json.loads(path.read_text(encoding="utf-8"))\n'
    ).encode("utf-8")
    manifest_bytes = (json.dumps(manifest, ensure_ascii=False, indent=2) + "\n").encode("utf-8")
    metadata_bytes = (
        "Metadata-Version: 2.1\n"
        f"Name: {KERNEL_PACKAGE_NAME}\n"
        f"Version: {norm_version}\n"
        "Summary: DLCVCAM RK3576 Linux kernel and device tree boot FIT package\n"
        "Requires-Python: >=3.8\n"
    ).encode("utf-8")
    wheel_meta_bytes = (
        "Wheel-Version: 1.0\n"
        "Generator: dlcvcam-build-kernel-wheel\n"
        "Root-Is-Purelib: false\n"
        f"Tag: {KERNEL_WHEEL_TAG}\n"
    ).encode("utf-8")

    img_hash = hashlib.sha256()
    with image_path.open("rb", buffering=0) as f:
        while True:
            chunk = f.read(IO_CHUNK_BYTES)
            if not chunk:
                break
            img_hash.update(chunk)
    img_b64 = base64.urlsafe_b64encode(img_hash.digest()).rstrip(b"=").decode("ascii")
    img_record = f"{KERNEL_IMAGE_MEMBER},sha256={img_b64},{fit_info['image_size']}"

    record_lines = [
        record_hash_entry(f"{KERNEL_MODULE_NAME}/__init__.py", init_bytes),
        record_hash_entry(KERNEL_MANIFEST_MEMBER, manifest_bytes),
        img_record,
        record_hash_entry(f"{dist_info}/METADATA", metadata_bytes),
        record_hash_entry(f"{dist_info}/WHEEL", wheel_meta_bytes),
        f"{dist_info}/RECORD,,",
    ]
    record_bytes = ("\n".join(record_lines) + "\n").encode("utf-8")

    output_dir.mkdir(parents=True, exist_ok=True)
    wheel_filename = f"{KERNEL_MODULE_NAME}-{norm_version}-{KERNEL_WHEEL_TAG}.whl"
    wheel_path = output_dir / wheel_filename
    tmp_path = output_dir / f".tmp_{wheel_filename}"
    try:
        with zipfile.ZipFile(tmp_path, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
            zf.writestr(f"{KERNEL_MODULE_NAME}/__init__.py", init_bytes)
            zf.writestr(KERNEL_MANIFEST_MEMBER, manifest_bytes)
            zf.write(image_path, KERNEL_IMAGE_MEMBER)
            zf.writestr(f"{dist_info}/METADATA", metadata_bytes)
            zf.writestr(f"{dist_info}/WHEEL", wheel_meta_bytes)
            zf.writestr(f"{dist_info}/RECORD", record_bytes)
        tmp_path.replace(wheel_path)
    finally:
        tmp_path.unlink(missing_ok=True)

    return wheel_path, manifest


def verify_kernel_wheel(
    wheel_path: Path, *, min_image_bytes: int = MIN_IMAGE_BYTES
) -> Dict[str, Any]:
    if not wheel_path.is_file():
        raise ValueError(f"wheel 文件不存在: {wheel_path}")
    if not zipfile.is_zipfile(wheel_path):
        raise ValueError(f"不是有效的 wheel zip 包: {wheel_path}")

    with zipfile.ZipFile(wheel_path, "r") as zf:
        names = set(zf.namelist())
        meta_entry = next((n for n in names if n.endswith(".dist-info/METADATA")), None)
        wheel_entry = next((n for n in names if n.endswith(".dist-info/WHEEL")), None)
        record_entry = next((n for n in names if n.endswith(".dist-info/RECORD")), None)
        if not meta_entry or not wheel_entry or not record_entry:
            raise ValueError("wheel 缺少 dist-info 元数据文件")

        meta_msg = Parser().parsestr(zf.read(meta_entry).decode("utf-8", errors="replace"))
        pkg_name = re.sub(r"[-_.]+", "-", (meta_msg.get("Name") or "").strip()).lower()
        pkg_version = (meta_msg.get("Version") or "").strip()
        if pkg_name != KERNEL_PACKAGE_NAME or not pkg_version:
            raise ValueError(f"METADATA 包名或版本异常: name={pkg_name}, version={pkg_version}")

        wheel_text = zf.read(wheel_entry).decode("utf-8", errors="replace")
        if f"Tag: {KERNEL_WHEEL_TAG}" not in wheel_text:
            raise ValueError(f"WHEEL 标签不是 {KERNEL_WHEEL_TAG}")

        if KERNEL_MANIFEST_MEMBER not in names:
            raise ValueError(f"wheel 缺少 {KERNEL_MANIFEST_MEMBER}")
        manifest = json.loads(zf.read(KERNEL_MANIFEST_MEMBER).decode("utf-8"))
        if not isinstance(manifest, dict):
            raise ValueError("manifest.json 格式无效")
        if manifest.get("schema_version") != 1:
            raise ValueError(f"不支持的 schema_version: {manifest.get('schema_version')}")
        if manifest.get("platform") != KERNEL_PLATFORM:
            raise ValueError(f"不支持的目标平台: {manifest.get('platform')}")
        if str(manifest.get("package_version") or "").strip() != pkg_version:
            raise ValueError("manifest.package_version 与 METADATA Version 不一致")

        image_member = str(manifest.get("image_file") or "")
        if (
            not image_member.startswith(f"{KERNEL_MODULE_NAME}/")
            or ".." in image_member.split("/")
            or image_member not in names
        ):
            raise ValueError(f"manifest.image_file 无效或不存在: {image_member}")

        expected_sha = str(manifest.get("image_sha256") or "").strip().lower()
        if len(expected_sha) != 64 or any(c not in "0123456789abcdef" for c in expected_sha):
            raise ValueError("manifest.image_sha256 格式无效")

        record_raw = zf.read(record_entry).decode("utf-8", errors="replace")
        for line in record_raw.splitlines():
            if not line.strip():
                continue
            parts = line.split(",")
            if len(parts) != 3:
                raise ValueError(f"RECORD 行格式无效: {line}")
            member, digest_spec, size_str = parts
            if member == record_entry:
                continue
            if member not in names:
                raise ValueError(f"RECORD 中的成员缺失: {member}")
            if not digest_spec.startswith("sha256="):
                raise ValueError(f"RECORD 缺少 sha256 校验: {member}")
            expected_b64 = digest_spec[len("sha256=") :]
            expected_size = int(size_str)
            h = hashlib.sha256()
            total = 0
            with zf.open(member, "r") as src:
                while True:
                    chunk = src.read(IO_CHUNK_BYTES)
                    if not chunk:
                        break
                    h.update(chunk)
                    total += len(chunk)
            actual_b64 = base64.urlsafe_b64encode(h.digest()).rstrip(b"=").decode("ascii")
            if total != expected_size or not hmac.compare_digest(actual_b64, expected_b64):
                raise ValueError(f"RECORD 校验失败: {member}")

        with tempfile.TemporaryDirectory(prefix="dlcvcam_kernel_verify_") as tmpdir:
            extracted = Path(tmpdir) / "boot.img"
            h = hashlib.sha256()
            with zf.open(image_member, "r") as src, extracted.open("wb") as dst:
                while True:
                    chunk = src.read(IO_CHUNK_BYTES)
                    if not chunk:
                        break
                    dst.write(chunk)
                    h.update(chunk)
            actual_sha = h.hexdigest()
            if not hmac.compare_digest(actual_sha, expected_sha):
                raise ValueError("boot.img SHA256 与 manifest 不一致")
            fit_info = verify_fit_boot_image(extracted, min_image_bytes=min_image_bytes)
            if fit_info["build_number"] != str(manifest.get("build_number") or ""):
                raise ValueError("boot.img 构建号与 manifest 不一致")
            if fit_info["kernel_release"] != str(manifest.get("kernel_release") or ""):
                raise ValueError("boot.img kernel_release 与 manifest 不一致")

    return manifest


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(description="构建或校验 dlcvcam-kernel wheel 包")
    parser.add_argument("--image", help="输入 RK3576 boot FIT 镜像路径")
    parser.add_argument(
        "--version",
        default="",
        help="PEP 440 软件包版本号（省略时按构建号 YYYYMMDDNN 自动推导为 YYYY.M.D.(NN-1)）",
    )
    parser.add_argument("--output-dir", default="dist", help="wheel 输出目录，默认 dist")
    parser.add_argument("--git-commit", default="", help="可选内核 Git 短哈希")
    parser.add_argument("--image-filename", default="", help="可选写入 manifest 的原始镜像文件名")
    parser.add_argument("--verify", help="仅校验已有 dlcvcam_kernel-*.whl 路径")
    args = parser.parse_args(argv)

    if args.verify:
        manifest = verify_kernel_wheel(Path(args.verify))
        print(json.dumps({"ok": True, "manifest": manifest}, ensure_ascii=False, indent=2))
        return 0

    if not args.image:
        parser.error("打包模式必须提供 --image，或使用 --verify <whl>")

    wheel_path, manifest = build_kernel_wheel(
        image_path=Path(args.image),
        version=args.version,
        output_dir=Path(args.output_dir),
        git_commit=args.git_commit,
        image_filename=args.image_filename,
    )
    print(
        json.dumps(
            {"ok": True, "wheel": str(wheel_path), "manifest": manifest},
            ensure_ascii=False,
            indent=2,
        )
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
