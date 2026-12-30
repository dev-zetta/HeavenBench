#!/usr/bin/env python3
"""Experimental packaging policy tests; no SDK download, renderer build or GPU."""
import ast
import hashlib
import importlib.util
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('package_metadata', ROOT / 'scripts/frame_generation_package_metadata.py')
metadata = importlib.util.module_from_spec(spec)
spec.loader.exec_module(metadata)


class HashCompatibilityTest(unittest.TestCase):
    def test_helpers_stream_exact_hashes_without_python311_api(self):
        helpers = [('scripts/fetch_fsr31.py', 'sha256_file'),
                   ('benchmark/src/rhi/frame_generation/verify_fsr31_source.py', 'sha256_file'),
                   ('benchmark/src/rhi/frame_generation/dlss_fetch_sdk.py', 'digest'),
                   ('scripts/frame_generation_package_metadata.py', 'sha')]
        large = bytes(range(256)) * 10000
        vectors = [(b'', 'e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855'),
                   (b'abc', 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad'),
                   (large, hashlib.sha256(large).hexdigest())]

        class BoundedReader(io.BytesIO):
            def read(self, size=-1):
                if not 0 < size <= 1024 * 1024:
                    raise AssertionError('SDK digest read was not bounded')
                return super().read(size)

        with mock.patch.dict(vars(hashlib)):
            vars(hashlib).pop('file_digest', None)
            for relative, function in helpers:
                with self.subTest(helper=relative):
                    path = ROOT / relative
                    ast.parse(path.read_text(), filename=str(path), feature_version=(3, 10))
                    spec = importlib.util.spec_from_file_location(path.stem + '_compat', path)
                    module = importlib.util.module_from_spec(spec)
                    spec.loader.exec_module(module)
                    for content, expected in vectors:
                        with mock.patch.object(Path, 'open', return_value=BoundedReader(content)):
                            self.assertEqual(getattr(module, function)(Path('fixture.bin')), expected)


class PackageMetadataTest(unittest.TestCase):
    def setUp(self):
        temporary = tempfile.TemporaryDirectory(prefix='heaven SDK package ')
        self.addCleanup(temporary.cleanup)
        self.root = Path(temporary.name)
        self.source = self.root / 'source'
        self.fg = self.source / 'benchmark/src/rhi/frame_generation'
        self.fg.mkdir(parents=True)
        (self.source / 'benchmark/CMakeLists.txt').write_text('project(HeavenBench VERSION 1.2.3 LANGUAGES CXX)\n')
        (self.fg / 'fsr31-source.sha256').write_text('fixture reviewed source lock\n')
        self.build = self.root / 'build'; self.build.mkdir()
        self.stage = self.root / 'stage'; self.stage.mkdir()
        self.binary = self.stage / 'heaven_benchmark.exe'; self.binary.write_bytes(b'fixture executable')
        self.licenses = self.stage / 'licenses'
        self.sdk = self.root / 'SDK source'; self.sdk.mkdir()
        self.headers = self.root / 'verified headers'; self.headers.mkdir()
        for relative, name in [('Kits/FidelityFX/docs/license.md', 'FidelityFX-SDK.txt'),
                ('third_party/SPIRV-Reflect/LICENSE', 'SPIRV-Reflect.txt')]:
            source = self.sdk / relative; source.parent.mkdir(parents=True, exist_ok=True); source.write_text(name)
            output = self.licenses / 'repository/packaging/licenses' / name
            output.parent.mkdir(parents=True, exist_ok=True); output.write_bytes(source.read_bytes())
        (self.headers / 'license.txt').write_text('verified Streamline notice')
        (self.headers / 'heavenbench-source.json').write_text('{"commit":"fixture","archive_sha256":"fixture"}')
        output = self.licenses / 'dependencies/Streamline/license.txt'; output.parent.mkdir(parents=True)
        output.write_bytes((self.headers / 'license.txt').read_bytes())
        shader = self.build / 'src/rhi/frame_generation/fsr31_shader_blobs.json'; shader.parent.mkdir(parents=True)
        shader.write_text(json.dumps({'spirv_validated': True, 'shaders': [{}] * 102}))
        self.archive = self.root / 'source.tar.gz'; self.archive.write_bytes(b'exact archive fixture')
        self.manifest = self.root / 'source-manifest.json'
        self.manifest.write_text(json.dumps({'source_archive': self.archive.name, 'source_sha256': metadata.sha(self.archive),
            'files': {'benchmark/CMakeLists.txt': metadata.sha(self.source / 'benchmark/CMakeLists.txt')}}))
        self.cache('ON', 'OFF')
        self.addCleanup(mock.patch.stopall)
        mock.patch.object(metadata, 'ROOT', self.source).start()
        mock.patch.object(metadata, 'FG', self.fg).start()
        self.verify = mock.patch.object(metadata, 'verify').start()

    def cache(self, fsr, dlss):
        (self.build / 'CMakeCache.txt').write_text(f'CMAKE_BUILD_TYPE:STRING=Release\nHEAVEN_CPU_ARCH:STRING=portable\n'
            f'CMAKE_HOME_DIRECTORY:INTERNAL={self.source / "benchmark"}\n'
            f'HEAVEN_ENABLE_FSR3:BOOL={fsr}\nHEAVEN_ENABLE_DLSS:BOOL={dlss}\n'
            f'HEAVEN_FSR31_SOURCE:PATH={self.sdk}\nHEAVEN_STREAMLINE_HEADERS:PATH={self.headers}\n')

    def write(self, providers='fsr3', platform='linux'):
        return metadata.write_metadata(self.build, self.stage, self.binary, self.licenses, self.manifest, providers, platform)

    def test_fsr_label_binary_source_and_validator_bindings(self):
        tag = self.write(); payload = json.loads((self.stage / 'experimental-frame-generation.json').read_text())
        self.assertEqual(tag, 'experimental-fsr3-' + metadata.sha(self.archive)[:12])
        self.assertEqual(payload['binary_sha256'], metadata.sha(self.binary))
        self.assertEqual(payload['default_frame_generation'], 'off')
        self.assertTrue(payload['sdk']['fsr3']['spirv_validated'])
        self.assertEqual(payload['sdk']['fsr3']['shader_permutations'], 102)
        self.assertIn('--lock', self.verify.call_args.args[0])
        self.assertIn('not qualified', payload['acceptance_scope'])

    def test_dlss_and_combined_labels_have_no_runtime_payload(self):
        for providers, fsr in [('dlss', 'OFF'), ('both', 'ON')]:
            with self.subTest(providers=providers):
                self.cache(fsr, 'ON'); self.write(providers, 'windows')
                payload = json.loads((self.stage / 'experimental-frame-generation.json').read_text())
                self.assertEqual(payload['providers_built'], providers)
                self.assertIn('not included', payload['sdk']['dlss']['runtime_plugins'])
                self.assertIn('--verify-only', self.verify.call_args.args[0])
                self.assertIn('HEAVEN_DLSS_PLUGIN_DIR', (self.stage / 'EXPERIMENTAL-FRAME-GENERATION.txt').read_text())

    def test_disabled_or_mismatched_providers_fail(self):
        self.cache('OFF', 'OFF')
        with self.assertRaisesRegex(ValueError, 'does not match'): self.write()
        self.cache('ON', 'ON')
        with self.assertRaisesRegex(ValueError, 'does not match'): self.write()
        self.cache('OFF', 'ON')
        with self.assertRaisesRegex(ValueError, 'does not match'): self.write('dlss', 'linux')

    def test_nvidia_plugins_are_rejected_even_when_nested(self):
        for name in ['sl.interposer.dll', 'sl.common.DLL', 'nvngx_dlssg.dll']:
            with self.subTest(name=name):
                plugin = self.stage / 'nested' / name; plugin.parent.mkdir(exist_ok=True); plugin.write_bytes(b'not distributable')
                with self.assertRaisesRegex(ValueError, 'bring-your-own'): self.write()
                plugin.unlink()

    def test_source_changes_and_archive_corruption_fail_closed(self):
        self.archive.write_bytes(b'corrupt source archive')
        with self.assertRaisesRegex(ValueError, 'checksum'): self.write()
        self.archive.write_bytes(b'exact archive fixture')
        (self.source / 'benchmark/CMakeLists.txt').write_text('edited after source snapshot')
        with self.assertRaisesRegex(ValueError, 'Source changed'): self.write()

    def test_missing_or_changed_sdk_notices_fail(self):
        notice = self.licenses / 'repository/packaging/licenses/FidelityFX-SDK.txt'
        notice.write_text('wrong notice')
        with self.assertRaisesRegex(ValueError, 'notice differs'): self.write()
        notice.unlink()
        with self.assertRaises(FileNotFoundError): self.write()

    def test_git_autocrlf_checkout_keeps_exact_pinned_fsr_notices(self):
        """Real Git/collector/notice comparison; SDK provenance remains mocked."""
        notices = [
            ('Kits/FidelityFX/docs/license.md', 'FidelityFX-SDK.txt',
             '32357259b965d6a8001e9e508ba60eda6034027c5923a7d226ffbaff813c2bfb'),
            ('third_party/SPIRV-Reflect/LICENSE', 'SPIRV-Reflect.txt',
             'c71d239df91726fc519c6eb72d318ec65820627232b2f796219e87dcf35d0ab4')]
        spec = importlib.util.spec_from_file_location('notice_collector', ROOT / 'scripts/collect_licenses.py')
        collector = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(collector)
        checkout = self.root / 'Git checkout'; checkout.mkdir()

        def git(*args):
            return subprocess.run(['git', '-C', str(checkout), *args],
                                  check=True, capture_output=True, text=True, timeout=30)

        git('init', '-q'); git('config', 'core.autocrlf', 'true'); git('config', 'core.safecrlf', 'false')
        attributes = (ROOT / '.gitattributes').read_bytes()
        exact_rules = {('packaging/licenses/' + name + ' -text').encode() for _, name, _ in notices}
        original_policy = b''.join(line for line in attributes.splitlines(keepends=True)
                                   if line.strip() not in exact_rules)
        (checkout / '.gitattributes').write_bytes(original_policy)
        pinned = {}
        for relative, name, expected_hash in notices:
            content = (ROOT / 'packaging/licenses' / name).read_bytes()
            self.assertEqual(hashlib.sha256(content).hexdigest(), expected_hash)
            pinned[name] = content
            path = checkout / 'packaging/licenses' / name
            path.parent.mkdir(parents=True, exist_ok=True); path.write_bytes(content)
            path = self.sdk / relative
            path.parent.mkdir(parents=True, exist_ok=True); path.write_bytes(content)
        git('add', '.gitattributes', 'packaging/licenses')

        # Minimal collector prerequisites; its real byte-copy path is unchanged.
        (checkout / 'LICENSE').write_text('Fixture project license\n')
        for vendor in collector.VENDORS:
            path = checkout / 'lib' / vendor
            path.mkdir(parents=True, exist_ok=True)
            (path / 'LICENSE').write_text('Fixture dependency license\n')
        for relative in ('lib/lz4/lz4.c', 'lib/filament/third_party/mikktspace/src/mikktspace.c'):
            path = checkout / relative
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text('/* Copyright fixture */\n')
        path = checkout / 'benchmark/third_party/stb_vorbis.c'
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('/* This software is available under 2 licenses. Copyright fixture */\n')

        paths = ['packaging/licenses/' + name for _, name, _ in notices]
        for label, policy, exact in [('original', original_policy, False), ('current', attributes, True)]:
            with self.subTest(policy=label):
                (checkout / '.gitattributes').write_bytes(policy)
                for relative in paths: (checkout / relative).unlink()
                git('checkout-index', '-f', '--', *paths)
                collected = self.root / ('collected-' + label)
                with mock.patch.object(collector, 'ROOT', checkout):
                    collector.collect(collected, [])
                for _, name, _ in notices:
                    checked_out = (checkout / 'packaging/licenses' / name).read_bytes()
                    copied = (collected / 'repository/packaging/licenses' / name).read_bytes()
                    self.assertEqual(copied, checked_out)
                    if exact:
                        self.assertEqual(copied, pinned[name])
                    else:
                        self.assertEqual(copied, pinned[name].replace(b'\n', b'\r\n'))
                    (self.licenses / 'repository/packaging/licenses' / name).write_bytes(copied)
                if exact:
                    self.write()
                else:
                    with self.assertRaisesRegex(ValueError, 'notice differs.*FidelityFX-SDK.txt'):
                        self.write()

        # Each pinned notice remains a strict byte comparison after the fix.
        for _, name, _ in notices:
            with self.subTest(tampered_notice=name):
                notice = self.licenses / 'repository/packaging/licenses' / name
                notice.write_bytes(pinned[name] + b' ')
                with self.assertRaisesRegex(ValueError, 'notice differs.*' + name): self.write()
                notice.write_bytes(pinned[name])


    def test_unvalidated_or_incomplete_shader_permutations_fail(self):
        shader = self.build / 'src/rhi/frame_generation/fsr31_shader_blobs.json'
        for receipt in [{'spirv_validated': False, 'shaders': [{}] * 102}, {'spirv_validated': True, 'shaders': [{}] * 101}]:
            shader.write_text(json.dumps(receipt))
            with self.assertRaisesRegex(ValueError, '102 FSR shader'): self.write()

    def test_sdk_verification_failure_prevents_metadata(self):
        self.verify.side_effect = ValueError('SDK source drift')
        with self.assertRaisesRegex(ValueError, 'SDK source drift'): self.write()
        self.assertFalse((self.stage / 'experimental-frame-generation.json').exists())


class RepositorySourceExportTest(unittest.TestCase):
    def test_forced_tracked_private_keys_rejected_and_public_certificates_preserved(self):
        with tempfile.TemporaryDirectory(prefix='heaven signing source policy ') as temporary:
            directory = Path(temporary)
            source = directory / 'repo'
            (source / 'benchmark').mkdir(parents=True)
            (source / 'scripts').mkdir()
            def git(*args):
                return subprocess.run(['git', '-C', str(source), *args], check=True,
                                      text=True, capture_output=True)
            git('init', '-q')
            (source / 'benchmark/CMakeLists.txt').write_text('project(HeavenBench VERSION 1.2.3 LANGUAGES CXX)\n')
            (source / '.gitignore').write_bytes((ROOT / '.gitignore').read_bytes())
            (source / 'scripts/export_build_sources.py').write_bytes((ROOT / 'scripts/export_build_sources.py').read_bytes())
            (source / 'public-certificate.pem').write_bytes(b'public PEM fixture')
            git('add', '.')
            git('-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.invalid', 'commit', '-qm', 'fixture')
            output = directory / 'packages'
            command = [sys.executable, str(ROOT / 'scripts/export_repository_sources.py'),
                       '--source-root', str(source), '--output-dir', str(output),
                       '--platform', 'android-arm64-v8a']
            result = subprocess.run(command, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            manifest = json.loads((output / 'source-manifest.json').read_text())
            self.assertIn('public-certificate.pem', manifest['files'])
            original = {path.name: path.read_bytes() for path in output.iterdir()}
            for name in ('private.jks', 'private.KeyStore', 'private.p12', 'private.PFX', '.keystore'):
                with self.subTest(name=name):
                    key = source / name
                    key.write_bytes(b'private fixture bytes, not a real key')
                    git('add', '-f', key.name)
                    rejected = subprocess.run(command, capture_output=True, text=True, timeout=30)
                    self.assertNotEqual(rejected.returncode, 0)
                    self.assertIn('private-key files', rejected.stderr)
                    self.assertNotIn('private fixture bytes', rejected.stdout + rejected.stderr)
                    self.assertEqual({path.name: path.read_bytes() for path in output.iterdir()}, original)
                    git('rm', '--cached', '--quiet', key.name)
                    key.unlink()

    def test_worktree_edits_included_and_ignored_plugins_excluded(self):
        with tempfile.TemporaryDirectory(prefix='heaven source policy ') as temporary:
            directory = Path(temporary); source = directory / 'repo'; source.mkdir()
            def git(*args):
                return subprocess.run(['git', '-C', str(source), *args], check=True, text=True, capture_output=True)
            git('init', '-q')
            (source / 'benchmark').mkdir(); (source / 'scripts').mkdir()
            (source / 'benchmark/CMakeLists.txt').write_text('project(HeavenBench VERSION 1.2.3 LANGUAGES CXX)\n')
            (source / '.gitignore').write_text('build/\n*.dll\n*.ung\n')
            (source / 'tracked.cpp').write_text('before')
            (source / 'removed.cpp').write_text('removed from current source')
            (source / 'scripts/export_build_sources.py').write_bytes((ROOT / 'scripts/export_build_sources.py').read_bytes())
            git('add', '.'); git('-c', 'user.name=Fixture', '-c', 'user.email=fixture@example.invalid', 'commit', '-qm', 'fixture')
            (source / 'tracked.cpp').write_text('current local edit')
            (source / 'removed.cpp').unlink()
            (source / 'new.cpp').write_text('new source used by build')
            (source / 'sl.interposer.dll').write_bytes(b'private plugin')
            (source / 'data.ung').write_bytes(b'original assets')
            output = directory / 'packages'
            result = subprocess.run([sys.executable, str(ROOT / 'scripts/export_repository_sources.py'), '--source-root', str(source),
                '--output-dir', str(output), '--platform', 'windows-experimental-dlss'], capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            manifest = json.loads((output / 'source-manifest.json').read_text())
            self.assertIn('tracked.cpp', manifest['files']); self.assertIn('new.cpp', manifest['files'])
            self.assertNotIn('sl.interposer.dll', manifest['files']); self.assertNotIn('data.ung', manifest['files'])
            self.assertNotIn('removed.cpp', manifest['files'])
            self.assertTrue(manifest['git_worktree_status'])
            self.assertEqual(manifest['source_sha256'], hashlib.sha256((output / manifest['source_archive']).read_bytes()).hexdigest())
            with tarfile.open(output / manifest['source_archive']) as archive:
                self.assertEqual(archive.extractfile('HeavenBench-1.2.3/tracked.cpp').read(), b'current local edit')
            previous_archive = (output / manifest['source_archive']).read_bytes()
            git('add', '-f', 'sl.interposer.dll')
            rejected = subprocess.run([sys.executable, str(ROOT / 'scripts/export_repository_sources.py'), '--source-root', str(source),
                '--output-dir', str(output), '--platform', 'windows-experimental-dlss'], capture_output=True, text=True, timeout=30)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn('bring-your-own NVIDIA runtime', rejected.stderr)
            self.assertEqual((output / manifest['source_archive']).read_bytes(), previous_archive)


class DistributionBoundaryTest(unittest.TestCase):
    def test_experimental_docker_graph_does_not_build_the_release_artifact(self):
        import re
        stages = {}; current = None
        for line in (ROOT / 'docker/Dockerfile').read_text().splitlines():
            if match := re.match(r'FROM (\S+) AS (\S+)', line):
                parent, current = match.groups(); stages[current] = {parent} if parent in stages else set()
            elif match := re.match(r'COPY --from=(\S+)', line):
                stages[current].add(match[1])
        def ancestors(stage):
            result = set(stages[stage])
            for dependency in stages[stage]: result |= ancestors(dependency)
            return result
        self.assertIn('linux-fsr3-build', ancestors('linux-fsr3-artifacts'))
        self.assertNotIn('linux-build', ancestors('linux-fsr3-artifacts'))
        self.assertNotIn('linux-fsr3-build', ancestors('linux-artifacts'))
        self.assertIn('linux-runtime-base', ancestors('linux-fsr3-artifacts'))
        self.assertIn('linux-runtime-base', ancestors('linux-artifacts'))

    def test_experimental_workflow_has_no_release_publish_trigger_or_permission(self):
        text = (ROOT / '.github/workflows/frame-generation.yml').read_text()
        self.assertIn('branches: [codex/frame-generation, main]', text)
        self.assertIn('workflow_dispatch:', text)
        self.assertIn('contents: read', text)
        for forbidden in ['contents: write', 'gh release', 'softprops/action-gh-release']:
            self.assertNotIn(forbidden, text)
        # Pull requests and main pushes run only the read-only provider contract
        # job; the heavy experimental package jobs must stay excluded from them.
        self.assertIn('fsr3-provider-contracts:', text)
        for job in ['linux-fsr3', 'windows-frame-generation']:
            section = text.split(f'  {job}:', 1)[1].split('\n    runs-on', 1)[0]
            self.assertIn("github.event_name != 'pull_request'", section)
            self.assertIn("github.ref != 'refs/heads/main'", section)


if __name__ == '__main__':
    unittest.main()
