#!/usr/bin/env python3
"""Capture a self-contained receipt from an installed, windowed Shipping player."""

import argparse
import datetime as dt
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import platform
import re
import struct
import subprocess
import sys
import tempfile


SHA_RE = re.compile(r"[0-9a-fA-F]{40}")
RECEIPT_PREFIX = "GPU adapter: "
RELEASE_MANIFEST_TYPE = "AetherGameRelease"
COOK_MANIFEST_TYPE = "CookManifest"


def digest(path):
    value = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(1024 * 1024), b""):
            value.update(block)
    return value.hexdigest()


def inspect_bmp(path):
    data = path.read_bytes()
    if len(data) < 54 or data[:2] != b"BM":
        raise ValueError("the player did not write a BMP capture")
    pixel_offset = struct.unpack_from("<I", data, 10)[0]
    dib_size = struct.unpack_from("<I", data, 14)[0]
    width, height = struct.unpack_from("<ii", data, 18)
    planes = struct.unpack_from("<H", data, 26)[0]
    bits_per_pixel = struct.unpack_from("<H", data, 28)[0]
    compression = struct.unpack_from("<I", data, 30)[0]
    if (dib_size < 40 or width <= 0 or height == 0 or planes != 1 or
            bits_per_pixel not in (24, 32) or compression != 0):
        raise ValueError("the BMP capture has unsupported dimensions or pixels")
    if pixel_offset < 14 + dib_size:
        raise ValueError("the BMP capture has an invalid pixel offset")
    bytes_per_pixel = bits_per_pixel // 8
    row_stride = ((width * bits_per_pixel + 31) // 32) * 4
    pixel_size = row_stride * abs(height)
    if pixel_offset > len(data) or pixel_size > len(data) - pixel_offset:
        raise ValueError("the BMP capture has truncated pixel data")
    colors = set()
    for row in range(abs(height)):
        start = pixel_offset + row * row_stride
        for column in range(width):
            offset = start + column * bytes_per_pixel
            # BI_RGB stores BGR in the first three bytes; 32-bit pixels' high byte is unused.
            colors.add(data[offset:offset + 3])
            if len(colors) > 1:
                break
        if len(colors) > 1:
            break
    if len(colors) < 2:
        raise ValueError("the BMP capture has no varied pixel evidence")
    return {"width": width, "height": abs(height), "bits_per_pixel": bits_per_pixel}


def read_json(path, label):
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, UnicodeError, json.JSONDecodeError) as error:
        raise SystemExit(f"{label} is unreadable: {path} ({error})") from error
    if not isinstance(value, dict):
        raise SystemExit(f"{label} is not a JSON object: {path}")
    return value


def release_entry(manifest, relative, label):
    files = manifest.get("files")
    if not isinstance(files, list):
        raise SystemExit("release manifest has no file list")
    matches = [entry for entry in files if isinstance(entry, dict) and
               str(entry.get("path", "")).casefold() == relative.casefold()]
    if len(matches) != 1:
        raise SystemExit(f"release manifest must list {label} exactly once: {relative}")
    return matches[0]


def release_relative_path(value, label):
    if not isinstance(value, str):
        raise SystemExit(f"release manifest {label} path is not a string")
    relative = PurePosixPath(value)
    if (not value or any(char in value for char in ("\\", ":", "\0")) or relative.is_absolute() or
            not relative.parts or relative.as_posix() != value or
            any(part.endswith((" ", ".")) for part in relative.parts)):
        raise SystemExit(f"release manifest {label} path is unsafe: {value}")
    return relative


def verify_release_provenance(player, release_path, engine_sha, config):
    release = read_json(release_path, "release manifest")
    if release.get("$type") != RELEASE_MANIFEST_TYPE or release.get("$version") != 1:
        raise SystemExit("release manifest is not an AetherGameRelease v1 manifest")
    if str(release.get("git_rev", "")).casefold() != engine_sha.casefold():
        raise SystemExit("release manifest git_rev does not match --engine-sha")
    root = release_path.parent
    try:
        player_relative = player.relative_to(root).as_posix()
    except ValueError as error:
        raise SystemExit("player is outside the release manifest directory") from error
    platform_name = release.get("platform")
    if not isinstance(platform_name, str) or not platform_name:
        raise SystemExit("release manifest has no platform")
    if platform_name.startswith(("windows", "macos")):
        platform_player = release_relative_path(release.get("launcher"), "launcher").as_posix()
    else:
        platform_player = "bin/aether_player"
    if player_relative != platform_player:
        raise SystemExit(
            f"player is not the release manifest's platform player: expected {platform_player}")
    player_entry = release_entry(release, player_relative, "player")
    player_hash = digest(player)
    if player_entry.get("bytes") != player.stat().st_size or player_entry.get("sha256") != player_hash:
        raise SystemExit("player does not match its release manifest entry")

    cook_path = root / "CookManifest.json"
    cook_entry = release_entry(release, cook_path.name, "cook manifest")
    if (not cook_path.is_file() or cook_entry.get("bytes") != cook_path.stat().st_size or
            cook_entry.get("sha256") != digest(cook_path)):
        raise SystemExit("CookManifest.json does not match its release manifest entry")
    cook = read_json(cook_path, "cook manifest")
    if cook.get("$type") != COOK_MANIFEST_TYPE or cook.get("$version") != 1:
        raise SystemExit("cook manifest is not a CookManifest v1 manifest")
    cook_config = str(cook.get("configuration", ""))
    requested_config = config.split(";", 1)[0].strip()
    if cook_config.casefold() != "shipping" or requested_config.casefold() != cook_config.casefold():
        raise SystemExit("cook manifest configuration does not match the requested Shipping config")
    if release.get("engine_version") != cook.get("engine_version"):
        raise SystemExit("release and cook manifests disagree on the engine version")

    toolchain = release.get("toolchain")
    if not isinstance(toolchain, dict):
        raise SystemExit("release manifest has no toolchain metadata")
    compiler = str(toolchain.get("compiler", "")).strip()
    compiler_version = str(toolchain.get("compiler_version", "")).strip()
    if not compiler or not compiler_version:
        raise SystemExit("release manifest has incomplete toolchain metadata")
    config_parts = [part.strip() for part in config.split(";")]
    expected_toolchain = f"{compiler} {compiler_version}"
    if len(config_parts) != 2 or config_parts[1].casefold() != expected_toolchain.casefold():
        raise SystemExit("requested config toolchain does not match the release manifest")

    paks = release.get("paks")
    if not isinstance(paks, list) or not paks:
        raise SystemExit("release manifest has no pak list")
    pak_paths = [release_relative_path(value, "pak") for value in paks]
    if len({str(path).casefold() for path in pak_paths}) != len(pak_paths):
        raise SystemExit("release manifest pak list contains duplicates")
    pak_directories = {path.parent for path in pak_paths}
    if (len(pak_directories) != 1 or pak_paths[0].parent.name.casefold() != "paks" or
            any(path.suffix.casefold() != ".apak" for path in pak_paths)):
        raise SystemExit("release manifest paks must be .apak files directly under one Paks directory")
    pak_relative_directory = pak_paths[0].parent
    pak_directory = root.joinpath(*pak_relative_directory.parts)
    installed_paks = []
    directory = root
    for part in pak_relative_directory.parts:
        directory /= part
        if directory.is_symlink():
            raise SystemExit("installed Paks do not match release manifest: directory is a symlink")
    if pak_directory.is_dir():
        installed_paks = [path for path in pak_directory.iterdir()
                          if path.suffix.casefold() == ".apak" and (path.is_file() or path.is_symlink())]
    if any(path.is_symlink() for path in installed_paks):
        raise SystemExit("installed Paks do not match release manifest: symlinked pack")
    declared_names = {path.name for path in pak_paths}
    installed_names = {path.name for path in installed_paks}
    if declared_names != installed_names:
        raise SystemExit("installed Paks do not match release manifest")
    pak_evidence = []
    pak_files = []
    # The normal player sorts discovered archives lexically before mounting.
    for relative in sorted(pak_paths, key=lambda path: path.name):
        path = pak_directory / relative.name
        entry = release_entry(release, str(relative), "pak")
        if (not path.is_file() or path.is_symlink() or
                entry.get("bytes") != path.stat().st_size or entry.get("sha256") != digest(path)):
            raise SystemExit(f"pak does not match its release manifest entry: {relative}")
        pak_evidence.append({"path": str(relative), "sha256": entry["sha256"]})
        pak_files.append(path)
    return release, release_path, cook_path, player_hash, toolchain, pak_evidence, pak_files


def parser():
    result = argparse.ArgumentParser(description=__doc__)
    result.add_argument("player", type=Path, help="Installed Shipping player executable")
    result.add_argument("--engine-sha", required=True, help="Exact 40-character engine commit SHA")
    result.add_argument("--config", required=True, help="Exact build configuration or release identifier")
    result.add_argument("--release-manifest", required=True, type=Path,
                        help="Installed GAME_MANIFEST.json that binds the player to the SHA/config")
    result.add_argument("--backend", required=True, choices=("d3d12", "vulkan"))
    result.add_argument("--driver-version", help="OS-reported driver version when the player receipt has none")
    result.add_argument("--frames", type=int, default=120)
    result.add_argument("--size", default="960x540")
    result.add_argument("--screenshot", type=Path, default=Path("gpu-evidence.bmp"))
    result.add_argument("--user-dir", type=Path, default=Path("gpu-evidence-profile"))
    result.add_argument("--output", type=Path, default=Path("gpu-evidence.json"))
    result.add_argument("--timeout", type=int, default=120)
    return result


def main(argv=None):
    args = parser().parse_args(argv)
    player = args.player.resolve()
    screenshot = args.screenshot.resolve()
    output = args.output.resolve()
    user_dir = args.user_dir.resolve()
    release_manifest = args.release_manifest.resolve()
    if len({screenshot, output, user_dir}) != 3:
        raise SystemExit("screenshot, output, and user directory must use distinct paths")
    release_root = release_manifest.parent
    for label, path in (("screenshot", screenshot), ("output", output), ("user directory", user_dir)):
        try:
            path.relative_to(release_root)
        except ValueError:
            continue
        raise SystemExit(f"{label} must be outside the installed release: {path}")
    if not player.is_file():
        raise SystemExit(f"player does not exist: {player}")
    if not SHA_RE.fullmatch(args.engine_sha):
        raise SystemExit("--engine-sha must be an exact 40-character commit SHA")
    if not args.config.strip():
        raise SystemExit("--config must describe the exact build configuration")
    if args.frames < 1 or args.timeout < 1:
        raise SystemExit("--frames and --timeout must be positive")
    if not re.fullmatch(r"[1-9][0-9]*x[1-9][0-9]*", args.size):
        raise SystemExit("--size must be positive WIDTHxHEIGHT")
    for label, path in (("screenshot", screenshot), ("output", output), ("user directory", user_dir)):
        if path.exists():
            raise SystemExit(f"{label} already exists; use a clean evidence path: {path}")
    (release, release_manifest, cook_manifest, player_hash, toolchain,
     pak_evidence, pak_files) = verify_release_provenance(
         player, release_manifest, args.engine_sha, args.config)
    release_manifest_hash = digest(release_manifest)
    cook_manifest_hash = digest(cook_manifest)

    launcher = [sys.executable, str(player)] if player.suffix.lower() == ".py" else [str(player)]
    # Do not rediscover archives relative to bin/ (or mount unverified files).
    pak_arguments = [argument for pak in pak_files for argument in ("--pak", str(pak))]
    command = [*launcher, *pak_arguments, "--require-hardware-gpu", "--backend", args.backend,
               "--frames", str(args.frames), "--size", args.size, "--report",
               "--screenshot", str(screenshot), "--user-dir", str(user_dir)]
    environment = dict(os.environ)
    environment.pop("AETHER_PLAYER_HEADLESS", None)
    run = subprocess.run(command, cwd=player.parent, env=environment, capture_output=True,
                         text=True, timeout=args.timeout)
    log = run.stdout + run.stderr
    if run.returncode != 0:
        raise SystemExit(f"hardware player exited {run.returncode}:\n{log}")
    (_, post_release_manifest, post_cook_manifest, post_player_hash, _,
     post_pak_evidence, _) = verify_release_provenance(
         player, release_manifest, args.engine_sha, args.config)
    if (digest(post_release_manifest) != release_manifest_hash or
            digest(post_cook_manifest) != cook_manifest_hash or
            post_player_hash != player_hash or post_pak_evidence != pak_evidence):
        raise SystemExit("installed release changed during the hardware run")

    lines = [line.removeprefix(RECEIPT_PREFIX) for line in log.splitlines()
             if line.startswith(RECEIPT_PREFIX)]
    if len(lines) != 1:
        raise SystemExit(f"expected one hardware adapter receipt, found {len(lines)}")
    try:
        adapter = json.loads(lines[0])
    except json.JSONDecodeError as error:
        raise SystemExit(f"invalid hardware adapter receipt: {error}") from error
    if adapter.get("backend") != args.backend or adapter.get("kind") != "hardware":
        raise SystemExit(f"player did not report the requested hardware backend: {adapter}")
    submitted_frames = adapter.get("submitted_frames")
    if (isinstance(submitted_frames, bool) or not isinstance(submitted_frames, int) or
            submitted_frames < 1):
        raise SystemExit("hardware receipt did not report a submitted GPU frame")
    name = adapter.get("name")
    identifiers = (adapter.get("vendor_id"), adapter.get("device_id"))
    if (not isinstance(name, str) or not name.strip() or
            any(isinstance(value, bool) or not isinstance(value, int) or
                value < 1 or value > 0xffffffff for value in identifiers)):
        raise SystemExit("hardware receipt has invalid adapter identity")
    driver = None
    driver_source = None
    for field in ("driver_version", "driver_version_raw"):
        value = adapter.get(field)
        if value is not None and str(value).strip():
            driver = str(value).strip()
            driver_source = "player"
            break
    if driver is None and args.driver_version is not None and args.driver_version.strip():
        driver = args.driver_version.strip()
        driver_source = "operator"
    if driver is None:
        raise SystemExit("driver version is missing; pass --driver-version from the test machine")
    if not screenshot.is_file():
        raise SystemExit("hardware run did not write the requested screenshot")
    try:
        capture = inspect_bmp(screenshot)
    except ValueError as error:
        raise SystemExit(str(error)) from error

    evidence = {
        "schema": "aether.hardware-gpu-evidence.v1",
        "captured_at_utc": dt.datetime.now(dt.timezone.utc).isoformat(),
        "engine_sha": args.engine_sha.lower(),
        "config": args.config,
        "platform": {"system": platform.system(), "release": platform.release(), "machine": platform.machine()},
        "adapter": adapter,
        "driver_version": str(driver),
        "driver_version_source": driver_source,
        "release": {"build_id": release.get("build_id"), "git_rev": release.get("git_rev"),
                    "manifest": release_manifest.name, "manifest_sha256": release_manifest_hash,
                    "cook_manifest": cook_manifest.name, "cook_manifest_sha256": cook_manifest_hash,
                    "toolchain": toolchain, "paks": pak_evidence},
        "player": {"name": player.name, "sha256": player_hash},
        "capture": {"name": screenshot.name, "sha256": digest(screenshot), **capture},
        "run": {"backend": args.backend, "frames": args.frames, "size": args.size,
                "arguments": command[len(launcher):]},
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = None
    try:
        with tempfile.NamedTemporaryFile(
                mode="w", encoding="utf-8", dir=output.parent,
                prefix=f".{output.name}.", suffix=".tmp", delete=False) as stream:
            temporary = Path(stream.name)
            stream.write(json.dumps(evidence, indent=2, sort_keys=True) + "\n")
        if output.exists():
            raise SystemExit(f"output already exists; use a clean evidence path: {output}")
        temporary.replace(output)
    finally:
        if temporary is not None:
            temporary.unlink(missing_ok=True)
    print(output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
