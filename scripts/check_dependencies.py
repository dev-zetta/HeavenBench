#!/usr/bin/env python3
"""Check HeavenBench's pinned C++, SDK, and Android dependencies against upstream.

Reads all version/commit pins directly from repository source files so there is
a single source of truth:
  - scripts/fetch_dependencies.sh  (Filament, JoltPhysics, libzip, RapidCheck,
                                    pocketfft, bcdec)
  - scripts/fetch_fsr31.py         (AMD FidelityFX SDK / FSR 3.1)
  - lib/lz4/lz4.h                  (vendored LZ4)
  - lib/nlohmann/json.hpp          (vendored nlohmann/json)
  - lib/OpenSubdiv/opensubdiv/version.h (vendored OpenSubdiv CPU subset)
  - android/versions.properties    (SDL2, Gradle)

Uses only the Python 3 standard library. Set GITHUB_TOKEN or GH_TOKEN to avoid
GitHub API unauthenticated rate limits.
"""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import urllib.error
import urllib.request

REPO_ROOT = Path(__file__).resolve().parent.parent


@dataclass
class DependencyPin:
    name: str
    source_file: str
    kind: str  # "github_release_commit", "github_head_commit", "git_head_commit", "github_release_semver", "github_sdl2_semver"
    upstream: str  # "owner/repo" for GitHub, or Git URL for git_head_commit
    pinned: str  # commit SHA or semver string
    note: str = ""


@dataclass
class CheckResult:
    name: str
    source_file: str
    upstream: str
    pinned: str
    latest: str
    latest_url: str
    status: str  # "up-to-date", "outdated", "error", "offline"
    detail: str = ""


def parse_shell_vars(text: str) -> dict[str, str]:
    """Extract simple KEY="VALUE" assignments from a shell script."""
    out: dict[str, str] = {}
    for match in re.finditer(r'^([A-Z0-9_]+)="([^"]*)"', text, re.MULTILINE):
        out[match.group(1)] = match.group(2)
    return out


def parse_properties(text: str) -> dict[str, str]:
    """Extract key=value pairs from a Java .properties file."""
    out: dict[str, str] = {}
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#") or "=" not in stripped:
            continue
        key, value = stripped.split("=", 1)
        out[key.strip()] = value.strip()
    return out


def parse_c_version_macros(text: str, prefix: str, parts: tuple[str, str, str]) -> str:
    """Read a 3-part integer version from C #define macros."""
    values: list[str] = []
    for part in parts:
        macro = f"{prefix}{part}"
        match = re.search(rf"^\s*#define\s+{re.escape(macro)}\s+(\d+)\b", text, re.MULTILINE)
        if not match:
            raise ValueError(f"Missing macro {macro}")
        values.append(match.group(1))
    return ".".join(values)


def parse_semver_tuple(raw: str) -> tuple[int, ...] | None:
    """Normalize tags like 'v1.10.0', 'v3_8_0', 'release-2.32.10', '8.13' -> (int, ...)."""
    cleaned = raw.strip()
    cleaned = re.sub(r"^(?:release-|v)", "", cleaned, flags=re.IGNORECASE)
    cleaned = cleaned.replace("_", ".")
    match = re.match(r"^(\d+(?:\.\d+)*)", cleaned)
    if not match:
        return None
    parts = [int(p) for p in match.group(1).split(".")]
    while len(parts) > 2 and parts[-1] == 0:
        parts.pop()
    return tuple(parts)


def load_pins(repo_root: Path = REPO_ROOT) -> list[DependencyPin]:
    """Read every tracked dependency pin from the repository."""
    pins: list[DependencyPin] = []

    fetch_sh = repo_root / "scripts/fetch_dependencies.sh"
    sh_vars = parse_shell_vars(fetch_sh.read_text(encoding="utf-8"))
    pins.extend([
        DependencyPin(
            name="Google Filament",
            source_file="scripts/fetch_dependencies.sh",
            kind="github_release_commit",
            upstream="google/filament",
            pinned=sh_vars["FILAMENT_UPSTREAM_REV"],
            note="Requires rebasing patches/filament/heavenbench.patch and regenerating materials if package version changes",
        ),
        DependencyPin(
            name="Jolt Physics",
            source_file="scripts/fetch_dependencies.sh",
            kind="github_release_commit",
            upstream="jrouwe/JoltPhysics",
            pinned=sh_vars["JOLT_REV"],
        ),
        DependencyPin(
            name="libzip",
            source_file="scripts/fetch_dependencies.sh",
            kind="github_release_commit",
            upstream="nih-at/libzip",
            pinned=sh_vars["LIBZIP_REV"],
        ),
        DependencyPin(
            name="RapidCheck",
            source_file="scripts/fetch_dependencies.sh",
            kind="github_head_commit",
            upstream="emil-e/rapidcheck",
            pinned=sh_vars["RAPIDCHECK_REV"],
        ),
        DependencyPin(
            name="bcdec",
            source_file="scripts/fetch_dependencies.sh",
            kind="github_head_commit",
            upstream="iOrange/bcdec",
            pinned=sh_vars["BCDEC_REV"],
        ),
        DependencyPin(
            name="pocketfft",
            source_file="scripts/fetch_dependencies.sh",
            kind="git_head_commit",
            upstream="https://gitlab.mpcdf.mpg.de/mtr/pocketfft.git",
            pinned=sh_vars["POCKETFFT_REV"],
        ),
    ])

    fsr_py = repo_root / "scripts/fetch_fsr31.py"
    fsr_match = re.search(r'^COMMIT\s*=\s*"([0-9a-f]{40})"', fsr_py.read_text(encoding="utf-8"), re.MULTILINE)
    if not fsr_match:
        raise ValueError(f"Could not find COMMIT pin in {fsr_py}")
    pins.append(DependencyPin(
        name="FidelityFX SDK (FSR 3.1)",
        source_file="scripts/fetch_fsr31.py",
        kind="github_release_commit",
        upstream="GPUOpen-LibrariesAndSDKs/FidelityFX-SDK",
        pinned=fsr_match.group(1),
        note="Optional experimental FSR 3.1 path; verify MIT license and shader/backend transforms on upgrade",
    ))

    lz4_h = repo_root / "lib/lz4/lz4.h"
    pins.append(DependencyPin(
        name="lz4",
        source_file="lib/lz4/lz4.h",
        kind="github_release_semver",
        upstream="lz4/lz4",
        pinned=parse_c_version_macros(
            lz4_h.read_text(encoding="utf-8"),
            "LZ4_VERSION_",
            ("MAJOR", "MINOR", "RELEASE"),
        ),
    ))

    json_hpp = repo_root / "lib/nlohmann/json.hpp"
    pins.append(DependencyPin(
        name="nlohmann/json",
        source_file="lib/nlohmann/json.hpp",
        kind="github_release_semver",
        upstream="nlohmann/json",
        pinned=parse_c_version_macros(
            json_hpp.read_text(encoding="utf-8"),
            "NLOHMANN_JSON_VERSION_",
            ("MAJOR", "MINOR", "PATCH"),
        ),
    ))

    osd_h = repo_root / "lib/OpenSubdiv/opensubdiv/version.h"
    pins.append(DependencyPin(
        name="OpenSubdiv (CPU subset)",
        source_file="lib/OpenSubdiv/opensubdiv/version.h",
        kind="github_release_semver",
        upstream="PixarAnimationStudios/OpenSubdiv",
        pinned=parse_c_version_macros(
            osd_h.read_text(encoding="utf-8"),
            "OPENSUBDIV_VERSION_",
            ("MAJOR", "MINOR", "PATCH"),
        ),
    ))

    android_props = parse_properties((repo_root / "android/versions.properties").read_text(encoding="utf-8"))
    pins.extend([
        DependencyPin(
            name="SDL2 (Android)",
            source_file="android/versions.properties",
            kind="github_sdl2_semver",
            upstream="libsdl-org/SDL",
            pinned=android_props["sdl"],
        ),
        DependencyPin(
            name="Gradle (Android)",
            source_file="android/versions.properties",
            kind="github_release_semver",
            upstream="gradle/gradle",
            pinned=android_props["gradle"],
        ),
    ])

    return pins


def github_get_json(path: str, token: str | None = None, timeout: int = 20) -> object:
    url = f"https://api.github.com{path}"
    headers = {
        "Accept": "application/vnd.github+json",
        "User-Agent": "HeavenBench-Dependency-Check",
        "X-GitHub-Api-Version": "2022-11-28",
    }
    if token:
        headers["Authorization"] = f"Bearer {token}"
    request = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(request, timeout=timeout) as response:
        return json.loads(response.read().decode("utf-8"))


def git_ls_remote_head(url: str, timeout: int = 20) -> str:
    env = os.environ.copy()
    env["GIT_TERMINAL_PROMPT"] = "0"
    proc = subprocess.run(
        ["git", "ls-remote", url, "HEAD"],
        check=True,
        capture_output=True,
        text=True,
        timeout=timeout,
        env=env,
    )
    for line in proc.stdout.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "HEAD":
            return parts[0]
    raise RuntimeError(f"No HEAD ref returned by git ls-remote for {url}")


def short_sha(sha: str) -> str:
    return sha[:10] if re.fullmatch(r"[0-9a-f]{40}", sha) else sha


def check_pin(pin: DependencyPin, token: str | None = None, offline: bool = False) -> CheckResult:
    if offline:
        return CheckResult(
            name=pin.name,
            source_file=pin.source_file,
            upstream=pin.upstream,
            pinned=short_sha(pin.pinned),
            latest="(offline)",
            latest_url="",
            status="offline",
            detail=pin.note,
        )

    try:
        if pin.kind == "github_release_commit":
            release = github_get_json(f"/repos/{pin.upstream}/releases/latest", token)
            assert isinstance(release, dict)
            tag = str(release["tag_name"])
            html_url = str(release.get("html_url", f"https://github.com/{pin.upstream}/releases/tag/{tag}"))
            commit = github_get_json(f"/repos/{pin.upstream}/commits/{tag}", token)
            assert isinstance(commit, dict)
            latest_sha = str(commit["sha"])
            up_to_date = latest_sha.lower() == pin.pinned.lower()
            return CheckResult(
                name=pin.name,
                source_file=pin.source_file,
                upstream=pin.upstream,
                pinned=short_sha(pin.pinned),
                latest=f"{tag} ({short_sha(latest_sha)})",
                latest_url=html_url,
                status="up-to-date" if up_to_date else "outdated",
                detail=pin.note if not up_to_date else "",
            )

        if pin.kind == "github_head_commit":
            commits = github_get_json(f"/repos/{pin.upstream}/commits?per_page=1", token)
            assert isinstance(commits, list) and commits
            latest_sha = str(commits[0]["sha"])
            html_url = str(commits[0].get("html_url", f"https://github.com/{pin.upstream}/commit/{latest_sha}"))
            up_to_date = latest_sha.lower() == pin.pinned.lower()
            return CheckResult(
                name=pin.name,
                source_file=pin.source_file,
                upstream=pin.upstream,
                pinned=short_sha(pin.pinned),
                latest=short_sha(latest_sha),
                latest_url=html_url,
                status="up-to-date" if up_to_date else "outdated",
                detail=pin.note if not up_to_date else "",
            )

        if pin.kind == "git_head_commit":
            latest_sha = git_ls_remote_head(pin.upstream)
            up_to_date = latest_sha.lower() == pin.pinned.lower()
            browse_url = pin.upstream[:-4] if pin.upstream.endswith(".git") else pin.upstream
            return CheckResult(
                name=pin.name,
                source_file=pin.source_file,
                upstream=pin.upstream,
                pinned=short_sha(pin.pinned),
                latest=short_sha(latest_sha),
                latest_url=browse_url,
                status="up-to-date" if up_to_date else "outdated",
                detail=pin.note if not up_to_date else "",
            )

        if pin.kind == "github_release_semver":
            release = github_get_json(f"/repos/{pin.upstream}/releases/latest", token)
            assert isinstance(release, dict)
            tag = str(release["tag_name"])
            html_url = str(release.get("html_url", f"https://github.com/{pin.upstream}/releases/tag/{tag}"))
            pinned_t = parse_semver_tuple(pin.pinned)
            latest_t = parse_semver_tuple(tag)
            if pinned_t is None or latest_t is None:
                raise ValueError(f"Unparseable version: pinned={pin.pinned!r}, latest={tag!r}")
            up_to_date = pinned_t >= latest_t
            return CheckResult(
                name=pin.name,
                source_file=pin.source_file,
                upstream=pin.upstream,
                pinned=pin.pinned,
                latest=tag,
                latest_url=html_url,
                status="up-to-date" if up_to_date else "outdated",
                detail=pin.note if not up_to_date else "",
            )

        if pin.kind == "github_sdl2_semver":
            releases = github_get_json(f"/repos/{pin.upstream}/releases?per_page=30", token)
            assert isinstance(releases, list)
            best_tag = None
            best_tuple: tuple[int, ...] | None = None
            best_url = f"https://github.com/{pin.upstream}/releases"
            for rel in releases:
                if not isinstance(rel, dict) or rel.get("prerelease") or rel.get("draft"):
                    continue
                tag = str(rel.get("tag_name", ""))
                if not re.match(r"^release-2\.", tag):
                    continue
                parsed = parse_semver_tuple(tag)
                if parsed is not None and (best_tuple is None or parsed > best_tuple):
                    best_tuple = parsed
                    best_tag = tag
                    best_url = str(rel.get("html_url", best_url))
            if best_tag is None or best_tuple is None:
                raise RuntimeError("No stable SDL 2.x release found in recent GitHub releases")
            pinned_t = parse_semver_tuple(pin.pinned)
            if pinned_t is None:
                raise ValueError(f"Unparseable SDL2 pin: {pin.pinned!r}")
            up_to_date = pinned_t >= best_tuple
            return CheckResult(
                name=pin.name,
                source_file=pin.source_file,
                upstream=pin.upstream,
                pinned=pin.pinned,
                latest=best_tag,
                latest_url=best_url,
                status="up-to-date" if up_to_date else "outdated",
                detail=pin.note if not up_to_date else "",
            )

        raise ValueError(f"Unknown pin kind: {pin.kind}")
    except (urllib.error.URLError, subprocess.SubprocessError, KeyError, ValueError, RuntimeError, AssertionError) as exc:
        return CheckResult(
            name=pin.name,
            source_file=pin.source_file,
            upstream=pin.upstream,
            pinned=short_sha(pin.pinned),
            latest="(check failed)",
            latest_url="",
            status="error",
            detail=str(exc),
        )


def format_text(results: list[CheckResult]) -> str:
    rows = [(r.name, r.status, r.pinned, r.latest, r.source_file) for r in results]
    widths = [max(len(h), *(len(row[i]) for row in rows)) for i, h in enumerate(("Dependency", "Status", "Pinned", "Latest", "Source"))]
    header = "  ".join(h.ljust(w) for h, w in zip(("Dependency", "Status", "Pinned", "Latest", "Source"), widths))
    sep = "  ".join("-" * w for w in widths)
    lines = [header, sep]
    for row, r in zip(rows, results):
        lines.append("  ".join(col.ljust(w) for col, w in zip(row, widths)))
        if r.detail:
            lines.append(f"    -> {r.detail}")
    return "\n".join(lines) + "\n"


def format_markdown(results: list[CheckResult]) -> str:
    icons = {
        "up-to-date": "✅ Up to date",
        "outdated": "⬆️ Update available",
        "error": "⚠️ Check failed",
        "offline": "⏸️ Offline",
    }
    outdated = [r for r in results if r.status == "outdated"]
    errors = [r for r in results if r.status == "error"]
    lines = [
        "## HeavenBench Dependency Check",
        "",
        f"- **Outdated:** {len(outdated)}",
        f"- **Up to date:** {sum(1 for r in results if r.status == 'up-to-date')}",
        f"- **Errors:** {len(errors)}",
        "",
        "| Dependency | Status | Pinned | Latest Upstream | Pin File |",
        "| --- | --- | --- | --- | --- |",
    ]
    for r in results:
        latest_cell = f"[{r.latest}]({r.latest_url})" if r.latest_url else r.latest
        lines.append(
            f"| {r.name} | {icons.get(r.status, r.status)} | `{r.pinned}` | {latest_cell} | `{r.source_file}` |"
        )
    notes = [r for r in results if r.detail]
    if notes:
        lines.extend(["", "### Notes", ""])
        for r in notes:
            lines.append(f"- **{r.name}:** {r.detail}")
    return "\n".join(lines) + "\n"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description="Check pinned HeavenBench dependencies against upstream.")
    parser.add_argument("--repo-root", type=Path, default=REPO_ROOT)
    parser.add_argument("--format", choices=("text", "markdown", "json"), default="text")
    parser.add_argument("--output", type=Path, help="Optional file path to write the formatted report")
    parser.add_argument("--markdown-output", type=Path, help="Optional secondary file path to also write a Markdown report")
    parser.add_argument("--offline", action="store_true", help="Parse local pins only; skip network queries")
    parser.add_argument("--fail-on-outdated", action="store_true", help="Exit 2 if any dependency is outdated")
    args = parser.parse_args(argv)

    token = os.environ.get("GITHUB_TOKEN") or os.environ.get("GH_TOKEN")
    pins = load_pins(args.repo_root)
    results = [check_pin(pin, token=token, offline=args.offline) for pin in pins]

    if args.format == "json":
        rendered = json.dumps([asdict(r) for r in results], indent=2) + "\n"
    elif args.format == "markdown":
        rendered = format_markdown(results)
    else:
        rendered = format_text(results)

    if args.output:
        args.output.parent.mkdir(parents=True, exist_ok=True)
        args.output.write_text(rendered, encoding="utf-8")
    else:
        sys.stdout.write(rendered)

    if args.markdown_output:
        args.markdown_output.parent.mkdir(parents=True, exist_ok=True)
        args.markdown_output.write_text(format_markdown(results), encoding="utf-8")

    if any(r.status == "error" for r in results):
        return 1
    if args.fail_on_outdated and any(r.status == "outdated" for r in results):
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
