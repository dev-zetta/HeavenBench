#!/usr/bin/env python3
"""Fetch the pinned official MIT FidelityFX SDK 2.4.0 (FSR 3.1.6) + SPIRV-Reflect source."""
import argparse
import hashlib
import json
from pathlib import Path, PurePath
import tarfile
import urllib.request

COMMIT = "7539ae8b6568ad29ed78a753404351daf3b5cca7"
SHA256 = "d45d803a1abda1b81acec6060d434371be2e4041efe41e583836226dbcce3453"
URL = f"https://codeload.github.com/GPUOpen-LibrariesAndSDKs/FidelityFX-SDK/tar.gz/{COMMIT}"

SPIRV_REFLECT_COMMIT = "add6af02277f4dbe88319e90612cdc1721bf9815"
SPIRV_REFLECT_SHA256 = "4312fd8fcc876b8c1acf8952c5df6999b33d57602b172e8336d54243f6f2380e"
SPIRV_REFLECT_URL = f"https://codeload.github.com/KhronosGroup/SPIRV-Reflect/tar.gz/{SPIRV_REFLECT_COMMIT}"
SPIRV_REFLECT_FILES = {
    "LICENSE",
    "spirv_reflect.c",
    "spirv_reflect.h",
    "include/spirv/unified1/spirv.h",
}

SDK_ALLOWED_PREFIXES = (
    "Kits/FidelityFX/api/include/",
    "Kits/FidelityFX/api/internal/",
    "Kits/FidelityFX/backend/vk/",
    "Kits/FidelityFX/framegeneration/include/",
    "Kits/FidelityFX/framegeneration/fsr3/include/",
    "Kits/FidelityFX/framegeneration/fsr3/internal/",
)
SDK_ALLOWED_FILES = {
    "3rdpartynotice.md",
    "Kits/FidelityFX/docs/license.md",
}


def manifest_key(path: PurePath) -> str:
    return path.as_posix()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(block)
    return digest.hexdigest()


def should_extract_sdk_member(relative: str) -> bool:
    if relative in SDK_ALLOWED_FILES:
        return True
    if not any(relative.startswith(prefix) for prefix in SDK_ALLOWED_PREFIXES):
        return False
    if "/dx12/" in relative or "/signedbin/" in relative:
        return False
    return True


def main():
    p = argparse.ArgumentParser()
    p.add_argument("--output", type=Path, default=Path("build/dependencies/fidelityfx-sdk-2.4.0"))
    p.add_argument("--archive", type=Path)
    p.add_argument("--spirv-reflect-archive", type=Path)
    a = p.parse_args()
    if not callable(getattr(tarfile, "data_filter", None)):
        raise SystemExit("FSR SDK extraction requires tarfile.data_filter (Python 3.10.12+, 3.11.4+, 3.12+, or equivalent backport)")

    archive = a.archive or a.output.parent / "fidelityfx-sdk-2.4.0.tar.gz"
    reflect_archive = a.spirv_reflect_archive or a.output.parent / "spirv-reflect.tar.gz"
    archive.parent.mkdir(parents=True, exist_ok=True)
    if not archive.exists():
        temporary = archive.with_suffix(".download")
        urllib.request.urlretrieve(URL, temporary)
        temporary.replace(archive)
    digest = sha256_file(archive)
    if digest != SHA256:
        raise SystemExit(f"FSR SDK archive checksum mismatch: {digest}")

    reflect_archive.parent.mkdir(parents=True, exist_ok=True)
    if not reflect_archive.exists():
        temporary = reflect_archive.with_suffix(".download")
        urllib.request.urlretrieve(SPIRV_REFLECT_URL, temporary)
        temporary.replace(reflect_archive)
    reflect_digest = sha256_file(reflect_archive)
    if reflect_digest != SPIRV_REFLECT_SHA256:
        raise SystemExit(f"SPIRV-Reflect archive checksum mismatch: {reflect_digest}")

    marker = a.output / "heavenbench-source.json"
    if marker.exists():
        receipt = json.loads(marker.read_text())
        if (receipt.get("archive_sha256") != SHA256 or receipt.get("commit") != COMMIT or
                receipt.get("spirv_reflect_sha256") != SPIRV_REFLECT_SHA256 or
                receipt.get("spirv_reflect_commit") != SPIRV_REFLECT_COMMIT):
            raise SystemExit("Existing SDK source has a different provenance marker")
        expected_files = receipt.get("files_sha256", {})
        if not expected_files:
            raise SystemExit("Existing SDK source lacks the source integrity manifest; fetch into a fresh directory")
        for relative, expected in expected_files.items():
            path = a.output / relative
            if not path.is_file() or path.is_symlink():
                raise SystemExit(f"Missing or replaced SDK source: {relative}")
            actual = sha256_file(path)
            if actual != expected:
                raise SystemExit(f"Modified SDK source: {relative}")
        actual_files = {manifest_key(path.relative_to(a.output)) for path in a.output.rglob("*") if path.is_file() and path != marker}
        if actual_files != set(expected_files):
            raise SystemExit("Unexpected files in pinned SDK source directory")
        print(a.output.resolve())
        return
    if a.output.exists() and any(a.output.iterdir()):
        raise SystemExit("Refusing to overwrite a nonempty SDK source directory")
    a.output.mkdir(parents=True, exist_ok=True)

    prefix = f"FidelityFX-SDK-{COMMIT}/"
    with tarfile.open(archive) as tar:
        for member in tar:
            if member.name == prefix[:-1] and member.isdir():
                continue
            if not member.name.startswith(prefix):
                raise SystemExit("Unexpected SDK archive prefix")
            relative = member.name[len(prefix):]
            if not relative or not should_extract_sdk_member(relative):
                continue
            member.name = relative
            tar.extract(member, a.output, filter="data")

    reflect_prefix = f"SPIRV-Reflect-{SPIRV_REFLECT_COMMIT}/"
    with tarfile.open(reflect_archive) as tar:
        for member in tar:
            if member.name == reflect_prefix[:-1] and member.isdir():
                continue
            if not member.name.startswith(reflect_prefix):
                raise SystemExit("Unexpected SPIRV-Reflect archive prefix")
            relative = member.name[len(reflect_prefix):]
            if relative not in SPIRV_REFLECT_FILES:
                continue
            member.name = f"third_party/SPIRV-Reflect/{relative}"
            tar.extract(member, a.output, filter="data")

    files = {manifest_key(path.relative_to(a.output)): sha256_file(path)
             for path in sorted(a.output.rglob("*")) if path.is_file()}
    marker.write_text(json.dumps({
        "commit": COMMIT,
        "archive_sha256": SHA256,
        "spirv_reflect_commit": SPIRV_REFLECT_COMMIT,
        "spirv_reflect_sha256": SPIRV_REFLECT_SHA256,
        "files_sha256": files,
    }, indent=2) + "\n")
    print(a.output.resolve())


if __name__ == "__main__":
    main()
