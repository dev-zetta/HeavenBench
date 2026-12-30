#!/usr/bin/env python3
"""Fetch the checksum-pinned official Microsoft DirectXShaderCompiler (DXC) toolchain.

Used only when building with -DHEAVEN_ENABLE_FSR3=ON to compile FidelityFX SDK
2.4.0 HLSL compute shaders to Vulkan 1.1 SPIR-V.
"""
import argparse
import hashlib
import os
from pathlib import Path
import platform
import tarfile
import urllib.request
import zipfile

VERSION = "v1.10.2611"
PLATFORMS = {
    "linux": {
        "filename": "linux_dxc_2026_11_25.x86_x64.tar.gz",
        "url": f"https://github.com/microsoft/DirectXShaderCompiler/releases/download/{VERSION}/linux_dxc_2026_11_25.x86_x64.tar.gz",
        "sha256": "71ee050836a94a9086dd8dfae37c7aa82e7bec55743f4601c3c38d6fb648f005",
        "binary": "bin/dxc",
    },
    "windows": {
        "filename": "dxc_2026_11_26.zip",
        "url": f"https://github.com/microsoft/DirectXShaderCompiler/releases/download/{VERSION}/dxc_2026_11_26.zip",
        "sha256": "c3a3a2ae487b80907671eb2b141749a875fe316f50de228d1bf20eb96374f113",
        "binary": "bin/x64/dxc.exe",
    },
}


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def host_platform() -> str:
    system = platform.system().lower()
    if system.startswith("linux"):
        return "linux"
    if system.startswith("windows"):
        return "windows"
    raise SystemExit(f"Unsupported host platform for DXC: {platform.system()}")


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--platform", choices=("linux", "windows"), default=host_platform())
    parser.add_argument("--output", type=Path, default=Path(f"build/toolchains/dxc-{VERSION}"))
    parser.add_argument("--archive", type=Path)
    args = parser.parse_args()

    spec = PLATFORMS[args.platform]
    binary = args.output / spec["binary"]
    if binary.is_file():
        print(binary.resolve())
        return

    archive = args.archive or args.output.parent / spec["filename"]
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        temporary = archive.with_suffix(".download")
        urllib.request.urlretrieve(spec["url"], temporary)
        temporary.replace(archive)
    digest = sha256_file(archive)
    if digest != spec["sha256"]:
        raise SystemExit(f"DXC archive checksum mismatch: {digest}")

    args.output.mkdir(parents=True, exist_ok=True)
    if spec["filename"].endswith(".tar.gz"):
        if not callable(getattr(tarfile, "data_filter", None)):
            raise SystemExit("DXC extraction requires tarfile.data_filter (Python 3.10.12+)")
        with tarfile.open(archive) as tar:
            tar.extractall(args.output, filter="data")
    else:
        with zipfile.ZipFile(archive) as zf:
            for member in zf.infolist():
                target = (args.output / member.filename).resolve()
                if not target.is_relative_to(args.output.resolve()):
                    raise SystemExit(f"Unsafe ZIP path: {member.filename}")
                zf.extract(member, args.output)

    if not binary.is_file():
        raise SystemExit(f"Extracted DXC archive is missing {spec['binary']}")
    if args.platform == "linux":
        os.chmod(binary, binary.stat().st_mode | 0o111)
    print(binary.resolve())


if __name__ == "__main__":
    main()
