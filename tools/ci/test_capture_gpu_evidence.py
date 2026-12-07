#!/usr/bin/env python3
"""Fixture-only tests for the physical GPU evidence capture wrapper."""

import json
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile
import textwrap
import unittest


CAPTURE = Path(__file__).with_name("capture_gpu_evidence.py")
SHA = "0123456789abcdef0123456789abcdef01234567"


class CaptureGpuEvidenceTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory(prefix="aether-gpu-evidence-")
        self.addCleanup(directory.cleanup)
        self.root = Path(directory.name).resolve()
        self.release = self.root / "install"
        self.release.mkdir()

    def player(self, receipt, *, code=0, screenshot=True, pixels=None, layout=".",
               name="shipping_player.py", expected_paks=None, mutate_pack=False):
        if pixels is None:
            pixels = bytes([0, 0, 0, 255, 0, 0, 0, 255, 0, 255, 255, 255, 0, 0, 0, 255])
        path = self.release / layout / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(textwrap.dedent(f"""\
            #!/usr/bin/env python3
            import json
            from pathlib import Path
            import struct
            import sys

            expected = {expected_paks!r}
            if expected is not None:
                paks = [sys.argv[i + 1] for i, flag in enumerate(sys.argv) if flag == '--pak']
                if paks != expected or not all(Path(path).is_file() for path in paks):
                    raise SystemExit('player did not receive the exact verified pack files')
                if {mutate_pack!r}:
                    Path(paks[0]).write_bytes(b'mutated during capture')
            if {screenshot!r}:
                target = Path(sys.argv[sys.argv.index('--screenshot') + 1])
                width, height = 2, 2
                pixels = {pixels!r}
                header = bytearray(54)
                header[:2] = b'BM'
                struct.pack_into('<I', header, 2, len(header) + len(pixels))
                struct.pack_into('<I', header, 10, 54)
                struct.pack_into('<I', header, 14, 40)
                struct.pack_into('<ii', header, 18, width, height)
                struct.pack_into('<HH', header, 26, 1, 32)
                target.write_bytes(header + pixels)
            print('GPU adapter: ' + json.dumps({receipt!r}))
            raise SystemExit({code})
            """), encoding="utf-8")
        path.chmod(0o755)
        return path

    def run_capture(self, player, *extra, config="Shipping; MSVC 19.44", pack_names=("Game.apak",),
                    pack_dir="Paks", manifest=None):
        if manifest is None:
            manifest = self.write_provenance(player, pack_names=pack_names, pack_dir=pack_dir)
        output = self.root / "evidence.json"
        shot = self.root / "capture.bmp"
        output.unlink(missing_ok=True)
        shot.unlink(missing_ok=True)
        result = subprocess.run([sys.executable, CAPTURE, player, "--engine-sha", SHA,
                                 "--config", config, "--backend", "d3d12",
                                 "--release-manifest", manifest,
                                 "--screenshot", shot, "--output", output, *extra],
                                cwd=self.root, capture_output=True, text=True, timeout=10)
        return result, output

    def write_provenance(self, player, *, sha=SHA, configuration="Shipping", pack_names=("Game.apak",),
                         pack_dir="Paks"):
        cook = self.release / "CookManifest.json"
        cook.write_text(json.dumps({"$type": "CookManifest", "$version": 1,
                                    "configuration": configuration, "engine_version": "0.0.0"}),
                        encoding="utf-8")

        paks = self.release / pack_dir
        paks.mkdir(parents=True, exist_ok=True)
        packs = [paks / name for name in pack_names]
        for pak in packs:
            pak.write_bytes(b"fixture pak " + pak.name.encode("ascii"))

        def entry(path):
            data = path.read_bytes()
            return {"path": path.relative_to(self.release).as_posix(), "bytes": len(data),
                    "sha256": hashlib.sha256(data).hexdigest()}

        player_relative = player.relative_to(self.release).as_posix()
        if player_relative.startswith("bin/"):
            platform, launcher = "linux-x64", "AETHER-01"
        elif ".app/" in player_relative:
            platform, launcher = "macos-arm64", player_relative
        else:
            platform, launcher = "windows-x64", player_relative
        manifest = self.release / "GAME_MANIFEST.json"
        manifest.write_text(json.dumps({"$type": "AetherGameRelease", "$version": 1,
                                        "build_id": "fixture-build", "git_rev": sha,
                                        "engine_version": "0.0.0",
                                        "platform": platform, "launcher": launcher,
                                        "toolchain": {"compiler": "MSVC", "compiler_version": "19.44"},
                                        "paks": [pak.relative_to(self.release).as_posix() for pak in packs],
                                        "files": [entry(player), entry(cook), *map(entry, packs)]}),
                            encoding="utf-8")
        return manifest

    @staticmethod
    def receipt(**updates):
        value = {"backend": "d3d12", "kind": "hardware", "name": "Fixture GPU",
                 "vendor_id": 1, "device_id": 2, "submitted_frames": 120}
        value.update(updates)
        return value

    def test_records_exact_build_driver_adapter_and_capture_hashes(self):
        result, output = self.run_capture(self.player(self.receipt()), "--driver-version", "32.0.15.6094")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        evidence = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(evidence["schema"], "aether.hardware-gpu-evidence.v1")
        self.assertEqual(evidence["engine_sha"], SHA)
        self.assertEqual(evidence["release"]["git_rev"], SHA)
        self.assertEqual(evidence["release"]["build_id"], "fixture-build")
        self.assertEqual(len(evidence["release"]["manifest_sha256"]), 64)
        self.assertEqual(len(evidence["release"]["cook_manifest_sha256"]), 64)
        self.assertEqual(evidence["release"]["toolchain"],
                         {"compiler": "MSVC", "compiler_version": "19.44"})
        self.assertEqual(evidence["release"]["paks"][0]["path"], "Paks/Game.apak")
        self.assertEqual(len(evidence["release"]["paks"][0]["sha256"]), 64)
        self.assertEqual(evidence["driver_version"], "32.0.15.6094")
        self.assertEqual(evidence["driver_version_source"], "operator")
        self.assertEqual(evidence["adapter"]["submitted_frames"], 120)
        self.assertIn("--require-hardware-gpu", evidence["run"]["arguments"])
        self.assertEqual((evidence["capture"]["width"], evidence["capture"]["height"]), (2, 2))
        self.assertEqual(len(evidence["player"]["sha256"]), 64)
        self.assertEqual(len(evidence["capture"]["sha256"]), 64)

    def test_passes_exact_verified_packs_on_both_release_layouts(self):
        names = ("Patch.apak", "Game.apak")  # manifest order differs from launcher order
        ordered = [str(self.release / "Paks" / name) for name in sorted(names)]
        for layout in (".", "bin"):
            with self.subTest(layout=layout):
                name = "aether_player" if layout == "bin" else "shipping_player.py"
                player = self.player(self.receipt(driver_version_raw=1234), layout=layout,
                                     name=name, expected_paks=ordered)
                result, output = self.run_capture(player, pack_names=names)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                evidence = json.loads(output.read_text(encoding="utf-8"))
                args = evidence["run"]["arguments"]
                self.assertEqual([args[i + 1] for i, flag in enumerate(args) if flag == "--pak"], ordered)

    def test_passes_exact_verified_packs_in_macos_bundle_layout(self):
        pack_dir = "AETHER-01.app/Contents/Resources/Paks"
        names = ("Patch.apak", "Game.apak")
        ordered = [str(self.release / pack_dir / name) for name in sorted(names)]
        player = self.player(self.receipt(driver_version_raw=1234),
                             layout="AETHER-01.app/Contents/MacOS", expected_paks=ordered)
        result, output = self.run_capture(player, pack_names=names, pack_dir=pack_dir)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        evidence = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual([pak["path"] for pak in evidence["release"]["paks"]],
                         [f"{pack_dir}/{name}" for name in sorted(names)])

    def test_rejects_inconsistent_directory_case_in_manifest(self):
        player = self.player(self.receipt(driver_version_raw=1234))
        manifest = self.write_provenance(player, pack_names=("Game.apak", "Patch.apak"))
        second_directory = self.release / "paks"
        if second_directory.exists():
            self.skipTest("test host uses case-insensitive paths")
        second_directory.mkdir()
        patch = self.release / "Paks" / "Patch.apak"
        (second_directory / patch.name).write_bytes(patch.read_bytes())
        data = json.loads(manifest.read_text(encoding="utf-8"))
        data["paks"][1] = "paks/Patch.apak"
        next(entry for entry in data["files"] if entry["path"] == "Paks/Patch.apak")["path"] = data["paks"][1]
        manifest.write_text(json.dumps(data), encoding="utf-8")
        result, output = self.run_capture(player, manifest=manifest)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("under one Paks directory", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_rejects_nonportable_pack_path_syntax(self):
        player = self.player(self.receipt(driver_version_raw=1234))
        for pack_path in ("C:/Paks/Game.apak", "C:Paks/Game.apak", "Paks/./Game.apak", "Paks//Game.apak"):
            with self.subTest(pack_path=pack_path):
                manifest = self.write_provenance(player)
                data = json.loads(manifest.read_text(encoding="utf-8"))
                data["paks"] = [pack_path]
                manifest.write_text(json.dumps(data), encoding="utf-8")
                result, output = self.run_capture(player, manifest=manifest)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("path is unsafe", result.stdout + result.stderr)
                self.assertFalse(output.exists())

    def test_rejects_unlisted_pack_symlink_before_launch(self):
        player = self.player(self.receipt())
        self.write_provenance(player)
        extra = self.release / "Paks" / "Override.apak"
        try:
            extra.symlink_to("Game.apak")
        except (OSError, NotImplementedError):
            self.skipTest("test host cannot create symlinks")
        result, output = self.run_capture(player, "--driver-version", "1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("installed Paks do not match", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_rejects_symlinked_ancestor_of_nested_paks_before_launch(self):
        player = self.player(self.receipt(), layout="AETHER-01.app/Contents/MacOS")
        resources = self.release / "AETHER-01.app" / "Contents" / "Resources"
        real_resources = self.release / "RealResources"
        real_resources.mkdir()
        try:
            resources.symlink_to(real_resources, target_is_directory=True)
        except (OSError, NotImplementedError):
            self.skipTest("test host cannot create directory symlinks")
        pack_dir = "AETHER-01.app/Contents/Resources/Paks"
        result, output = self.run_capture(player, "--driver-version", "1", pack_dir=pack_dir)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("directory is a symlink", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_accepts_driver_from_vulkan_style_receipt(self):
        result, output = self.run_capture(self.player(self.receipt(driver_version_raw=1234)))
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        evidence = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(evidence["driver_version"], "1234")
        self.assertEqual(evidence["driver_version_source"], "player")

        result, output = self.run_capture(
            self.player(self.receipt(driver_version="")), "--driver-version", "32.0.15.6094")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        evidence = json.loads(output.read_text(encoding="utf-8"))
        self.assertEqual(evidence["driver_version"], "32.0.15.6094")
        self.assertEqual(evidence["driver_version_source"], "operator")

    def test_rejects_blank_driver_provenance(self):
        for receipt, extra in ((self.receipt(driver_version="   "), ()),
                               (self.receipt(), ("--driver-version", "   "))):
            with self.subTest(source="player" if receipt.get("driver_version") else "operator"):
                result, output = self.run_capture(self.player(receipt), *extra)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("driver version is missing", result.stdout + result.stderr)
                self.assertFalse(output.exists())

    def test_rejects_invalid_adapter_identity_types(self):
        cases = ((self.receipt(name="   "), "adapter identity"),
                 (self.receipt(vendor_id="1"), "adapter identity"),
                 (self.receipt(device_id=True), "adapter identity"),
                 (self.receipt(submitted_frames=True), "submitted GPU frame"))
        for receipt, message in cases:
            with self.subTest(receipt=receipt):
                result, output = self.run_capture(
                    self.player(receipt), "--driver-version", "1")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stdout + result.stderr)
                self.assertFalse(output.exists())

    def test_refuses_uncontrolled_or_incomplete_evidence(self):
        cases = [
            (self.receipt(kind="software"), 0, True, ["--driver-version", "1"], "requested hardware backend"),
            (self.receipt(submitted_frames=0), 0, True, ["--driver-version", "1"], "submitted GPU frame"),
            (self.receipt(), 0, True, [], "driver version is missing"),
            (self.receipt(), 0, False, ["--driver-version", "1"], "did not write"),
            (self.receipt(), 7, True, ["--driver-version", "1"], "exited 7"),
        ]
        for index, (receipt, code, screenshot, extra, message) in enumerate(cases):
            with self.subTest(index=index):
                result, output = self.run_capture(self.player(receipt, code=code, screenshot=screenshot), *extra)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stdout + result.stderr)
                self.assertFalse(output.exists())

        for pixels, message in ((bytes([0, 0, 0, 255]) * 4, "no varied pixel evidence"),
                                (bytes([0, 0, 0, 255, 1, 0, 0, 255]), "truncated pixel data")):
            with self.subTest(message=message):
                result, output = self.run_capture(
                    self.player(self.receipt(), pixels=pixels), "--driver-version", "1")
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stdout + result.stderr)
                self.assertFalse(output.exists())

    def test_rejects_uniform_bgr_with_varying_unused_bytes(self):
        pixels = bytes([5, 20, 95, 0, 5, 20, 95, 64, 5, 20, 95, 128, 5, 20, 95, 255])
        result, output = self.run_capture(
            self.player(self.receipt(), pixels=pixels), "--driver-version", "1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("no varied pixel evidence", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_rejects_ambiguous_sha_before_launch(self):
        player = self.player(self.receipt())
        result = subprocess.run([sys.executable, CAPTURE, player, "--engine-sha", "deadbeef",
                                 "--config", "Shipping", "--backend", "d3d12",
                                 "--release-manifest", self.release / "GAME_MANIFEST.json"],
                                cwd=self.root, capture_output=True, text=True, timeout=10)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("40-character", result.stdout + result.stderr)

    def test_rejects_release_provenance_mismatch_before_launch(self):
        player = self.player(self.receipt())
        for manifest_sha, configuration, mutate_player, message in (
                ("f" * 40, "Shipping", False, "git_rev"),
                (SHA, "Development", False, "Shipping config"),
                (SHA, "Shipping", True, "player does not match")):
            with self.subTest(message=message):
                manifest = self.write_provenance(player, sha=manifest_sha, configuration=configuration)
                if mutate_player:
                    player.write_text(player.read_text(encoding="utf-8") + "\n# changed\n", encoding="utf-8")
                result = subprocess.run(
                    [sys.executable, CAPTURE, player, "--engine-sha", SHA, "--config", "Shipping; MSVC 19.44",
                     "--backend", "d3d12", "--release-manifest", manifest],
                    cwd=self.root, capture_output=True, text=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(message, result.stdout + result.stderr)
                player = self.player(self.receipt())

    def test_rejects_release_mutation_during_capture(self):
        expected = [str(self.release / "Paks" / "Game.apak")]
        player = self.player(self.receipt(), expected_paks=expected, mutate_pack=True)
        result, output = self.run_capture(player, "--driver-version", "1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("pak does not match", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_rejects_listed_executable_that_is_not_platform_player(self):
        player = self.player(self.receipt(driver_version_raw=1234))
        manifest = self.write_provenance(player)
        helper = self.release / "helper.py"
        helper.write_bytes(player.read_bytes())
        data = json.loads(manifest.read_text(encoding="utf-8"))
        payload = helper.read_bytes()
        data["files"].append({"path": helper.name, "bytes": len(payload),
                              "sha256": hashlib.sha256(payload).hexdigest()})
        manifest.write_text(json.dumps(data), encoding="utf-8")
        result, output = self.run_capture(helper, manifest=manifest)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("platform player", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_rejects_unlisted_pack_or_toolchain_mismatch_before_launch(self):
        player = self.player(self.receipt())
        extra = self.release / "Paks" / "Override.apak"
        extra.parent.mkdir(exist_ok=True)
        extra.write_bytes(b"unlisted")
        result, output = self.run_capture(player, "--driver-version", "1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("installed Paks do not match", result.stdout + result.stderr)
        self.assertFalse(output.exists())

        extra.unlink()
        result, output = self.run_capture(
            player, "--driver-version", "1", config="Shipping; MSVC 19.43")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("toolchain does not match", result.stdout + result.stderr)
        self.assertFalse(output.exists())

    def test_refuses_to_overwrite_evidence_or_reuse_a_profile(self):
        player = self.player(self.receipt())
        for argument, existing in (("--screenshot", self.root / "capture.bmp"),
                                   ("--output", self.root / "evidence.json"),
                                   ("--user-dir", self.root / "profile")):
            with self.subTest(argument=argument):
                manifest = self.write_provenance(player)
                if argument == "--user-dir":
                    existing.mkdir(exist_ok=True)
                else:
                    existing.write_text("keep", encoding="utf-8")
                command = [sys.executable, CAPTURE, player, "--engine-sha", SHA,
                           "--config", "Shipping", "--backend", "d3d12",
                           "--release-manifest", manifest,
                           "--driver-version", "1", argument, existing]
                result = subprocess.run(command, cwd=self.root, capture_output=True, text=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("already exists", result.stdout + result.stderr)
                if existing.is_dir():
                    existing.rmdir()
                else:
                    existing.unlink()

    def test_preserves_unrelated_temporary_receipt_path(self):
        player = self.player(self.receipt())
        temporary = self.root / "evidence.json.tmp"
        temporary.write_text("keep", encoding="utf-8")
        result, output = self.run_capture(player, "--driver-version", "1")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(output.is_file())
        self.assertEqual(temporary.read_text(encoding="utf-8"), "keep")

    def test_refuses_evidence_and_profile_paths_inside_release(self):
        player = self.player(self.receipt())
        for argument, inside in (("--screenshot", self.release / "evidence.bmp"),
                                 ("--output", self.release / "evidence.json"),
                                 ("--user-dir", self.release / "profile")):
            with self.subTest(argument=argument):
                result, output = self.run_capture(
                    player, "--driver-version", "1", argument, inside)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("must be outside the installed release", result.stdout + result.stderr)
                self.assertFalse(output.exists())
                self.assertFalse(inside.exists())

    def test_refuses_colliding_evidence_paths_before_launch(self):
        player = self.player(self.receipt())
        shot = self.root / "capture.bmp"
        output_path = self.root / "evidence.json"
        for argument, collision in (("--output", shot),
                                    ("--user-dir", shot),
                                    ("--user-dir", output_path)):
            with self.subTest(argument=argument, collision=collision.name):
                result, output = self.run_capture(
                    player, "--driver-version", "1", argument, collision)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn("must use distinct paths", result.stdout + result.stderr)
                self.assertFalse(output.exists())
                self.assertFalse(shot.exists())


if __name__ == "__main__":
    unittest.main()
