"""Unit tests for scripts/check_dependencies.py."""

from __future__ import annotations

import json
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import check_dependencies as cd  # noqa: E402


class CheckDependenciesTest(unittest.TestCase):
    def test_load_pins_reads_all_repository_pins(self) -> None:
        pins = cd.load_pins(REPO_ROOT)
        names = {pin.name for pin in pins}
        self.assertEqual(
            names,
            {
                "Google Filament",
                "Jolt Physics",
                "libzip",
                "RapidCheck",
                "bcdec",
                "pocketfft",
                "FidelityFX SDK (FSR 3.1)",
                "lz4",
                "nlohmann/json",
                "OpenSubdiv (CPU subset)",
                "SDL2 (Android)",
                "Gradle (Android)",
            },
        )
        for pin in pins:
            self.assertTrue(pin.pinned, f"{pin.name} has empty pin")

    def test_parse_semver_tuple_normalizes_formats(self) -> None:
        self.assertEqual(cd.parse_semver_tuple("v1.10.0"), (1, 10))
        self.assertEqual(cd.parse_semver_tuple("1.10.0"), (1, 10))
        self.assertEqual(cd.parse_semver_tuple("v3_8_0"), (3, 8))
        self.assertEqual(cd.parse_semver_tuple("release-2.32.10"), (2, 32, 10))
        self.assertEqual(cd.parse_semver_tuple("v8.13.0"), (8, 13))
        self.assertEqual(cd.parse_semver_tuple("8.13"), (8, 13))
        self.assertIsNone(cd.parse_semver_tuple("not-a-version"))

    def test_check_pin_semver_outdated_and_up_to_date(self) -> None:
        pin = cd.DependencyPin("lz4", "lib/lz4/lz4.h", "github_release_semver", "lz4/lz4", "1.10.0")
        with patch.object(cd, "github_get_json", return_value={"tag_name": "v1.10.0", "html_url": "https://example/v1.10.0"}):
            res = cd.check_pin(pin)
        self.assertEqual(res.status, "up-to-date")

        with patch.object(cd, "github_get_json", return_value={"tag_name": "v1.11.0", "html_url": "https://example/v1.11.0"}):
            res = cd.check_pin(pin)
        self.assertEqual(res.status, "outdated")
        self.assertEqual(res.latest, "v1.11.0")

    def test_check_pin_sdl2_ignores_sdl3_and_prereleases(self) -> None:
        pin = cd.DependencyPin("SDL2 (Android)", "android/versions.properties", "github_sdl2_semver", "libsdl-org/SDL", "2.32.10")
        fake_releases = [
            {"tag_name": "release-3.2.8", "prerelease": False, "draft": False, "html_url": "https://example/3.2.8"},
            {"tag_name": "release-2.32.12", "prerelease": True, "draft": False, "html_url": "https://example/2.32.12"},
            {"tag_name": "release-2.32.10", "prerelease": False, "draft": False, "html_url": "https://example/2.32.10"},
        ]
        with patch.object(cd, "github_get_json", return_value=fake_releases):
            res = cd.check_pin(pin)
        self.assertEqual(res.status, "up-to-date")
        self.assertEqual(res.latest, "release-2.32.10")

    def test_check_pin_release_commit_and_git_head(self) -> None:
        sha = "8ec3b42c7e7b0a7fc95918c9298052811b0cfdeb"
        pin = cd.DependencyPin("Google Filament", "scripts/fetch_dependencies.sh", "github_release_commit", "google/filament", sha)
        with patch.object(
            cd,
            "github_get_json",
            side_effect=[
                {"tag_name": "v1.81.2", "html_url": "https://example/v1.81.2"},
                {"sha": sha},
            ],
        ):
            res = cd.check_pin(pin)
        self.assertEqual(res.status, "up-to-date")
        self.assertIn("v1.81.2", res.latest)

        git_pin = cd.DependencyPin("pocketfft", "scripts/fetch_dependencies.sh", "git_head_commit", "https://example/pocketfft.git", sha)
        with patch.object(cd, "git_ls_remote_head", return_value="0" * 40):
            res = cd.check_pin(git_pin)
        self.assertEqual(res.status, "outdated")

    def test_offline_cli_formats(self) -> None:
        for fmt in ("text", "markdown", "json"):
            with self.subTest(fmt=fmt):
                with patch("sys.stdout") as fake_out:
                    buf: list[str] = []
                    fake_out.write.side_effect = buf.append
                    code = cd.main(["--offline", "--format", fmt])
                self.assertEqual(code, 0)
                output = "".join(buf)
                if fmt == "json":
                    data = json.loads(output)
                    self.assertEqual(len(data), 12)
                else:
                    self.assertIn("Google Filament", output)


if __name__ == "__main__":
    unittest.main()
