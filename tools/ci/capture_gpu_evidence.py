#!/usr/bin/env python3
"""Capture a self-contained receipt from an installed, windowed Shipping player."""

import argparse
import datetime as dt
import hashlib
import json
import os
from pathlib import Path
import platform
import re
import struct
import subprocess
import sys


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
    return release, release_path, cook_path, player_hash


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
    release, release_manifest, cook_manifest, player_hash = verify_release_provenance(
        player, release_manifest, args.engine_sha, args.config)

    launcher = [sys.executable, str(player)] if player.suffix.lower() == ".py" else [str(player)]
    command = [*launcher, "--require-hardware-gpu", "--backend", args.backend,
               "--frames", str(args.frames), "--size", args.size, "--report",
               "--screenshot", str(screenshot), "--user-dir", str(user_dir)]
    environment = dict(os.environ)
    environment.pop("AETHER_PLAYER_HEADLESS", None)
    run = subprocess.run(command, cwd=player.parent, env=environment, capture_output=True,
                         text=True, timeout=args.timeout)
    log = run.stdout + run.stderr
    if run.returncode != 0:
        raise SystemExit(f"hardware player exited {run.returncode}:\n{log}")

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
    if not isinstance(adapter.get("submitted_frames"), int) or adapter["submitted_frames"] < 1:
        raise SystemExit("hardware receipt did not report a submitted GPU frame")
    if not adapter.get("name") or not adapter.get("vendor_id") or not adapter.get("device_id"):
        raise SystemExit("hardware receipt is missing adapter identity")
    driver = None
    driver_source = None
    for field in ("driver_version", "driver_version_raw"):
        if adapter.get(field) not in (None, ""):
            driver = adapter[field]
            driver_source = "player"
            break
    if driver is None and args.driver_version not in (None, ""):
        driver = args.driver_version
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
                    "manifest": release_manifest.name, "manifest_sha256": digest(release_manifest),
                    "cook_manifest": cook_manifest.name, "cook_manifest_sha256": digest(cook_manifest)},
        "player": {"name": player.name, "sha256": player_hash},
        "capture": {"name": screenshot.name, "sha256": digest(screenshot), **capture},
        "run": {"backend": args.backend, "frames": args.frames, "size": args.size,
                "arguments": command[len(launcher):]},
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    temporary = output.with_name(output.name + ".tmp")
    temporary.write_text(json.dumps(evidence, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    temporary.replace(output)
    print(output)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
