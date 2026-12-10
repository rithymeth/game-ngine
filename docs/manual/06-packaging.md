# Packaging and shipping

## One command from project to package

    aether_package Game.aproject --out dist/Game --config shipping

That is the whole of it. `aether_package` cooks the project, stages the player
named for the project, its DLLs and the cooked archive beside it, writes
`PackageManifest.json`, and verifies the result before it returns:

    dist/Game/Game.exe                 the player, named for the project
    dist/Game/*.dll                    the player's DLLs (Windows)
    dist/Game/Paks/Game.apak           the cooked content
    dist/Game/Paks/CookManifest.json   what went into it
    dist/Game/PackageManifest.json     sizes, CRC-32s, and what built it
    dist/Game/THIRD_PARTY_NOTICES.md   the libraries the engine links
    dist/Game/licenses/                their licences

Run `dist/Game/Game.exe`. Check a package at any time with
`aether_pak verify-package dist/Game`; it compares every listed file against its
size and CRC-32 and prints what differs.
Packaging requires a readable startup scene in the cooked archive. If the
scene is unset, missing, or cannot be loaded, packaging fails without replacing a previous build. A
content-only cook with `aether_cook` can still omit the startup scene.

Add `--smoke` to start the packaged game headless for a few frames before the
command returns, so a package that cannot run is a failed command rather than
something you find out later:

    aether_package Game.aproject --out dist/Game --config shipping --smoke

Use a separate output folder for a different project name, including after a
rename. The packager refuses to replace a package for another project in place.
Choose an output folder outside the project's `Content` folder so generated
packages stay out of the asset library. This also applies to linked paths
that point inside `Content`.
The startup scene is a path relative to `Content`, such as
`Scenes/Alternate.ascene`. A saved Windows-style separator also works when
the project is moved to another platform. The same applies to content-relative
`always_cook` entries and `--always` arguments. Keep a trailing separator
when naming a folder, so the cooker includes its contents.

### Ship localized HUD images

Author the widget with the base image, such as `UI/logo.png`. Put the regional
art alongside it, for example `Content/UI/logo.km-KH.png`. Add the exact
variant path `UI/logo.km-KH.png` to the project's `always_cook` list along
with any base assets not already referenced. Equivalently, add
`--always UI/logo.km-KH.png` when packaging from the command line. The base
asset and a matching language column in an `.astrings` file do not make the
variant reachable by themselves.

Verify the variant is listed in `Paks/CookManifest.json`, then launch the
Shipping build and switch from English to Khmer and back without restarting.
The widget should show the localized art while Khmer is selected; if no
variant matches, it shows the base image. The headless smoke check does not
verify this visual change.

The smoke run starts the game from its own empty scratch folder outside the
package, then removes only that folder. Relative output paths work, and
parallel builds do not share smoke state. What `verify-package` checked is
still what is there. Smoke passes only if the player exits successfully and
reports the requested number of simulation frames. A custom `--player` used
with smoke must support the current player's `--report --log-file` result.
`--smoke-frames <n>` changes the default of three.
If the packaged player does not exit within 60 seconds, the smoke check stops
it and fails the command without deleting the package. Use
`--smoke-timeout <seconds>` to change that limit. Both options require
`--smoke`; without it the command fails before writing a package.
With `--key`, the smoke player receives the same key for that launch. You do
not need to set `AETHER_PAK_KEY` yourself for the smoke test.

On Linux or macOS build agents without graphics dependencies, configure with
`-DAETHER_BUILD_WINDOWING=OFF -DAETHER_BUILD_VULKAN=OFF`. The resulting player
requires `--headless` and cannot capture screenshots. When supplied to the player, `--frames`
must be a positive integer; malformed values fail instead of silently running
zero or unintended frames. For an end-to-end package
check, build `aether_new aether_loc_tool aether_package aether_cook aether_pak
aether_player`, then run `ctest --test-dir build -R '^packaged_project_headless_'
--output-on-failure`. This builds strict Shipping packages, moves them to a
new folder, then checks startup and 60 simulation frames with the source
project moved aside. It covers all six starters when their required modules
are enabled. It checks movement from input for every starter except Blank, and
checks that the 3D packages include the models their scenes use. These checks
do not verify rendered output.

A Vulkan-enabled player can verify pixels without a window, even if built with
`AETHER_BUILD_WINDOWING=OFF`. Run the package executable, not the editor:

~~~sh
./MyGame --offscreen --frames 12 --size 320x180 --screenshot frame.bmp --user-dir ./CaptureData
~~~

`--offscreen` advances a bounded simulation, renders with Vulkan and writes the
last frame. It needs both `--frames` and `--screenshot`. It is separate from the
simulation-only `--headless` mode. A missing Vulkan backend, unusable device or
failed readback is an error, not a headless success. To check the relocated
Shipping 2D starter end to end, run `tools/ci/test_packaged_project.py` with
`--template platformer_2d --offscreen-pixels` and the six Vulkan-enabled,
windowless build tools supplied through `--headless-build-tools`. The check
requires tile, hero and background pixels in the captured image. A software
Vulkan device is valid for pixel evidence, but does not prove physical GPU
behavior or native window presentation.
If the editor command layer is enabled, also build `aether_package_runner_smoke`.
The Blank check then exercises the editor's Build and Package and Launch
commands with a relative output path; no editor window is needed. In the
editor, save or discard pending documents and save or revert Project Settings
before starting a new build. The packager uses the saved files on disk.

`PackageManifest.json` records the project name, the game's own version, the
configuration and the engine version, so a folder somebody ships you can be
identified without running it -- and a bug report can start from the build that
produced it. The game version is the project's `version` field, separate from
`engine_version`: one says which build of the game this is, the other which
build of the engine made it.

The packaged executable carries the game's own identity: `Game.exe`'s Windows
version resource says the project's name and `version`, with the window title as
its description, and its icon is the project's `icon` file. The player has
neither of its own, so without this a shipped game showed nothing in Properties,
a file name in Task Manager and the default application icon everywhere. This is
Windows-only; elsewhere the executable is a plain copy.

The notices and licences are staged automatically, because a package
redistributes LZ4, zstd, Jolt, Recast, Luau and the rest whether or not anyone
remembers to copy their terms. They are covered by the manifest like every other
file, so a package that lost one fails verification.

The player is found automatically -- beside `aether_package`, or the one the
engine was built with -- so a build tree needs no arguments beyond the project
and the destination. Pass `--player <aether_player>` to stage a different one,
for example a release build from another configuration. `--strict` fails the
cook on any warning instead of shipping past it.

The editor and the command line package with the same code. In the editor it is
**Tools > Project > Build and Package**, which adds a progress bar, a log, a Cancel button and
Launch. A scripted or CI build uses `aether_package`; the two cannot drift apart, because they are
one function.

After a successful package, **Verify package** checks the last staged
distribution's file sizes and checksums without rebuilding or launching it.
Changing the Output folder field does not change which package this verifies.
Any differences appear in the build log. After reopening the editor, use
**Verify output folder** to check a saved package without rebuilding it.
Set **Output folder** to the folder that contains `PackageManifest.json`.
Verifying a saved package does not enable **Launch** in the editor.
For a freshly staged game, **Smoke test** runs three headless frames from a
temporary folder with isolated user data. It does not use or change the
Launch arguments. To pass, the player must exit cleanly and report exactly
three completed frames once in its log. A clean exit alone is not a pass.
A custom player must support the current `--report` and `--log-file` options.
On failure, the build log also shows recent player warnings and errors.
The temporary log is removed with the test data.
This is not a graphics test. Use **Warnings and errors only** to hide normal
build progress, and **Copy log** to copy the visible diagnostic text.

For the editor's **Launch** arguments, put double quotes around values that
contain spaces, for example `--user-dir "Player Data"`. Backslashes in Windows
paths are literal. This field passes arguments directly to the player, not to
a shell. The window logs when the game exits and shows its exit code if it
did not exit normally. A successful launch starts the process; it does not
guarantee the game reached a playable scene.

To record startup diagnostics from either the editor or the standalone
player, put `--log-file "<absolute path to a log file>"` first in the player
arguments. Choose a path outside the package to keep its files unchanged.
The log is replaced each run. Putting the option first also lets the
player record an invalid-arguments error. Do not share logs without
reviewing them for your local paths and project details.
If a new packaging attempt fails or is cancelled, **Launch** stays disabled
until a package succeeds. Earlier package files are not removed by this rule.
If the staged data archive disappears after a successful build, **Launch**
names the missing archive instead of starting a player that would exit.
Restore the archive or package again; use `aether_pak verify-package` to check
the integrity of the complete distribution.

### Before shipping a Windows editor build

The hosted Windows MSVC job builds with Vulkan disabled. Its test and package
results are useful, but do not prove the graphical editor opened. Use a
Windows machine with a working Vulkan driver for the release check.

From an x64 Visual Studio Developer PowerShell, configure a separate build
directory and request the graphical editor target explicitly:

```powershell
cmake -S . -B build-editor-win -G "Visual Studio 17 2022" -A x64 -DAETHER_BUILD_EDITOR_UI=ON -DAETHER_BUILD_VULKAN=ON
cmake --build build-editor-win --config Release --target aether_editor_shell aether_player aether_pak
```

Check the configure output: it should report either an installed Vulkan SDK
or a generated import library from the installed loader DLL. The latter uses
MSVC's `dumpbin` and `lib`, so it can work without a full SDK. If configure
reports that Vulkan was disabled, stop rather than counting a tools-only
build as an editor pass.

To require measured pixels from the cooked 2D Platformer (rather than a
headless skip), build the test target and run the focused test:

```powershell
cmake --build build-editor-win --config Release --target aether_tests
$env:AETHER_TEST_FILTER = 'Templates_ThePlayerDrawsThePlatformer2D'
$env:AETHER_REQUIRE_PLATFORMER_PIXELS = '1'
try {
    & ./build-editor-win/tests/Release/aether_tests.exe
    if ($LASTEXITCODE -ne 0) { throw 'Packaged 2D Platformer pixel check failed.' }
} finally {
    Remove-Item Env:AETHER_TEST_FILTER,Env:AETHER_REQUIRE_PLATFORMER_PIXELS -ErrorAction SilentlyContinue
}
```

This offscreen Vulkan test reads a cooked frame and checks for tile, hero, and
background pixels. With no usable Vulkan device, it reports a skip unless
pixels are required. `AETHER_TEST_REQUIRE_RUN=1` also rejects a skipped test.
A headless skip is not graphical evidence and does not replace the window check.

For the Shipping HUD atlas-growth, hit-bounds, font-fallback, and live
localized-art checks, a build without Vulkan or D3D12 now reports `[SKIP]`,
not `[PASS]`. To require that every case selected by a focused
`AETHER_TEST_FILTER` runs, also set `AETHER_TEST_REQUIRE_RUN=1`. A filter
that matches no cases fails regardless of this setting. The GPU parity and
render-texture readback cases also skip when no usable backend is available.
Strict mode checks explicit skips; it does not make a software adapter count
as a physical GPU.

Before the interactive check, open the built editor on a disposable
`.aproject` and capture a bounded screenshot:

```powershell
$editor = (Resolve-Path ./build-editor-win/editor/shell/Release/aether_editor_shell.exe).Path
$project = (Resolve-Path '<path-to-disposable-project.aproject>').Path
Remove-Item Env:AETHER_EDITOR_HEADLESS -ErrorAction SilentlyContinue
$env:AETHER_EDITOR_MAX_FRAMES = '120'
$env:AETHER_EDITOR_SCREENSHOT = Join-Path $PWD ('editor-preflight-{0}.png' -f [guid]::NewGuid())
try {
    & $editor $project
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $env:AETHER_EDITOR_SCREENSHOT)) {
        throw 'The editor preflight did not capture a fresh screenshot.'
    }
} finally {
    Remove-Item Env:AETHER_EDITOR_MAX_FRAMES,Env:AETHER_EDITOR_SCREENSHOT -ErrorAction SilentlyContinue
}
```

Confirm a real editor window appeared and the log reports `Vulkan, window`,
not `offscreen`. Inspect the capture before treating the preflight as passed.
Then reopen the editor without the capture settings:

1. Create a fresh **2D Platformer** from **New Project**. Confirm the scene
   renders and the character moves in Play mode, then stop.
2. Make a visible scene edit. Open **Build and Package** and confirm **Cook**
   and **Package** are unavailable until the scene is saved. Save, enable
   **Fail on cook warnings**, select **Shipping** and package to a separate
   folder outside the source project.
3. Verify the distribution with `aether_pak verify-package <package-folder>`.
   Move the source project aside and relocate the package. Start the
   packaged executable from an empty working directory, then confirm the
   edited scene renders and still responds to movement.
4. Record the commit, GPU and graphics backend, verification result, and
   captures from the editor and the relocated standalone player.

## Cook and pack separately

To inspect what a cook produced, or to run a cooked build from a source tree,
cook and play in two steps:

    aether_cook Game.aproject --out Paks --config shipping
    aether_player --pak Paks

`aether_cook` collects what the game reaches (the startup scene, everything it
refers to, and the folders on the **always cook** list), converts textures to
block-compressed form, and writes `.apak` archives. `aether_player` mounts them
and runs the game without the editor.
`aether_cook`, `aether_package`, and `aether_pak create` accept
`--compression auto|lz4|zstd|none`. Omit the option to keep automatic
compression. Missing or unrecognized values are errors, not a fallback to
`auto`.
Cooked textures are cached by source content and cook settings in the project's
`Intermediate/DerivedDataCache` folder. A repeat cook reuses unchanged texture
output; `aether_cook` reports how many textures were reused and cooked.

For opt-in virtual geometry asset preparation, pass `--clusters` to
`aether_cook` or `aether_package`. It adds cluster hierarchies for eligible
static primitives to the existing `.amesh` format, with separate cache entries
from ordinary cooks. It may increase cook time and package size. When virtual
geometry is separately enabled with `AETHER_VIRTUAL_GEOMETRY=1`, the player
can use a matching multilevel hierarchy instead of building it at load time;
other meshes use the runtime builder as before. Do not combine it with
`aether_cook --no-imported`.

For multiplayer games, `tools/package_server.sh` packages the same cook with the
headless `aether_server` as a `.tar.gz` with SHA-256 checksums; see
[Dedicated servers](15-dedicated-server.md).

## Packaged audio

The player runs the existing `AudioSource`, `AudioListener` and `ReverbZone`
components, sound cues (`.acue`) and sequence audio keys. Cue names and wave names
are content-relative paths, such as `Audio/shot.acue` and `Audio/shot.wav`.
WAV, Ogg Vorbis and FLAC waves are streamed from the package. An asset named by
a **path string** is followed by the cooker like a GUID reference: a scene that
names a cue pulls the cue in, and the cue pulls the waves it names. The **always
cook** list is for content nothing refers to at all -- audio a script plays by
name, for example, which no file can point at.

Windowed players start the platform audio output, with the existing null backend
when no device is available. Headless runs render audio on the frame thread;
they do not open a device. Master/Music/SFX/Voice volumes follow player settings.
Invalid packaged waves are reported during scene load; cue diagnostics are
available from the audio system. Animation sequence keys still require a player
animation host.

C++ hosts can inspect `Game::AudioSystem()` after loading a scene. Call
`Game::StartAudioOutput()` to enable device output. Replacing the scene stops the
old output; call it again for the new scene. Scheduled gameplay kit stages follow
the replacement scene while custom stages registered through `Game::Systems()`
remain registered.

## Strict release cooking and package checks

For a release candidate, add `--strict` to `aether_cook`, or check **Fail on
cook warnings** in Build and Package. Strict validation reports every warning
and fails before writing a new archive. Missing roots, broken asset references,
failed imports and unreadable helper files are among the warnings that block a
strict cook. Importer setting warnings include the asset source path and also
block a strict cook. A normal cook still reports warnings without failing, so they can
be investigated during development. Packaging stages the cooked content,
player, DLLs and manifest before installation. A staging or installation
failure restores the previous package files.
Cancellation is honored after cooking and before each installation step. A
cancelled update keeps the previous package; cancelling after the final
manifest has been installed does not undo a completed package. Packaging
refuses linked destinations and unexpected file types: `Paks` must be a
directory, and the player, DLLs and manifest must be regular files. This
prevents an update from deleting a same-named directory containing user files.
The packager also refuses to replace `Paks` or `licenses` if they contain
items not listed in the previous package manifest. Put custom archives or
licences somewhere safe, or choose a different output folder.
If rollback itself fails, the error identifies the backup folder retained
for recovery. Do not run concurrent updates into the same package directory.

The packaged folder includes `PackageManifest.json`, listing the player,
copied DLLs, archive and cook manifest with byte counts and CRC-32 values.
Run `aether_pak verify-package <packaged-directory>` to detect missing or
changed files. Use `aether_pak verify <archive.apak>` to check the archive's
entries too. CRC-32 detects accidental damage; it does not authenticate a
release or replace signing.
`aether_cook --pak-name <name>` accepts a single filename stem; the output
directory is supplied separately with `--out`. Names containing path separators,
NUL characters or `:` drive/stream syntax are rejected before cooking.
Verification rejects linked manifests and linked parents of listed files,
including a linked `Paks` folder. Manifest entries must use normalized relative
paths without NUL characters or `:` stream/drive syntax, and reference regular
files. Repeated paths are rejected, including ASCII case variants on Windows.
Verification covers the listed files; it does not reject unrelated extra files
or protect against files being changed concurrently with verification.

## Configurations

**Debug** logs everything; **Development** logs info and a stats line every
second; **Shipping** logs only warnings and errors and drops editor-only data.

## Project settings

The window's title, size and vsync, the startup scene, the fixed timestep,
physics layers and the quality presets (resolution scale, shadow cascades and
resolution, MSAA) are in **Project Settings** and are cooked into the game; the
player picks the default preset or one named with `--quality`.
Use **Choose startup scene** to select a scene from the project's Content
Browser, then **Save** before packaging. **Revert** keeps the previously
saved startup scene. If you move or rename the startup scene or its folder
in the Content Browser, the editor updates the path in Project Settings.
**Save** to use the new location in a package.

## Patches, DLC and encryption

- `--patch-of Game.apak --pak-name Game_p1` writes only what changed since a base
  archive; a patch named to sort later wins, and can remove files.
- `--dlc Name` cooks the always-cook roots as a DLC, leaving out what the base
  already has; mounting it adds its assets.
- `--key <64 hex digits>` encrypts an archive (ChaCha20); the player opens it
  with `--key`, `AETHER_PAK_KEY`, or a key built in at compile time.
  In the editor, **Launch** uses the key from the successful package build.
  Changing encryption settings affects the next build, not the package already staged.

## Plugins

A project's **Plugins** tool lists the engine's and the project's plugins and
turns them on; the cooker records which, and the player starts their runtime
modules before the first scene loads.

## Game releases, patches and rollback (Linux, Windows and macOS)

`tools/ship/aether_ship.py` (Python 3 standard library only) packages a cooked
game for release and installs, patches and rolls it back on the player's
machine. `tools/ship/build_release.sh --build build --out dist` runs the whole
AETHER-01 flow: a strict shipping cook, the package, and a sample patch.

    aether_ship.py package --build build --cooked Paks --version 1.0.0 --out dist
    aether_ship.py install --archive AETHER-01-linux-x64.tar.gz --sums SHA256SUMS.txt --dest ~/Games/AETHER-01
    ~/Games/AETHER-01/AETHER-01            # the launcher; extra arguments go to aether_player
    aether_ship.py verify --install ~/Games/AETHER-01
    aether_ship.py make-patch --from v1/AETHER-01-linux-x64.tar.gz --to v2/AETHER-01-linux-x64.tar.gz --out patch.tar.gz
    aether_ship.py apply --install ~/Games/AETHER-01 --patch patch.tar.gz --sums SHA256SUMS.txt
    aether_ship.py rollback --install ~/Games/AETHER-01
    aether_ship.py check-symbols --install ~/Games/AETHER-01 --symbols AETHER-01-linux-x64-symbols.tar.gz

`package` writes:

- `AETHER-01-linux-x64.tar.gz`: `bin/aether_player` (stripped), the launcher,
  `Paks/*.apak`, `CookManifest.json`, notices, `licenses/` and `GAME_MANIFEST.json`.
- `AETHER-01-linux-x64-symbols.tar.gz`: the player's debug info, split with
  `objcopy --only-keep-debug`, at `.build-id/xx/rest.debug` (the layout gdb's
  `debug-file-directory` uses), plus `SYMBOLS.json`.
- `AETHER-01-linux-x64.manifest.json`: the release manifest, with the package and
  symbols archive hashes, and `SHA256SUMS.txt`.

`GAME_MANIFEST.json` lists the project, version, `build_id` (a hash of every
installed path and its SHA-256), git revision, engine and minimum engine
version, the toolchain (from the build's CMake cache), the player's shared
library dependencies, licenses, the paks in mount order (by name; later paks
win), symbols with their GNU build-ids, and every file's size and SHA-256.
Packaging the same build and cook twice gives byte-identical archives (sorted
entries, fixed owner, mtime from `SOURCE_DATE_EPOCH`). Fresh cooks from clean
copies are byte-identical too (sub-asset GUIDs are derived, not random).

A patch holds only the files that changed (usually an `aether_cook --patch-of`
delta pak), the files it removes, and the new manifest. `apply` checks the
archive against `SHA256SUMS.txt` (when given), the installed files against
their manifest, that the patch was built from the installed `build_id`, every
patch file against the new manifest, and the minimum engine version when the
patch keeps the installed player. It then patches a copy (`<dir>.staging`),
checks the copy against the new manifest, and switches it in with two
renames, keeping the old version as `<dir>.previous`. A patch can replace an
old package directory with a file only if removing its old package files
leaves no user files or folders in the way. A refused patch leaves the
install unchanged. `rollback` swaps `<dir>` and `<dir>.previous`, so you
can run it again to return to the update. If the machine stops between the
two renames, the next `apply` or `rollback` finishes the switch.
The player writes saves and settings to the user folder (`--user-dir`, or the
OS's folder), outside the install. Files inside the install that the manifest
doesn't list (a `Saved/` folder, for example) are copied over on both apply and
rollback. If a patch would overwrite a file that the installed release
doesn't own, the updater names the conflicting file and leaves the install
unchanged. Move that file aside before retrying.

Install the system Vulkan loader (`libvulkan1` on Ubuntu) to run the player,
including `--headless`. The manifest's `runtime_dependencies` lists the
libraries the player needs. **CI status (2026-12-10):** the `game-ship` job that
tests install, launch, patch, rollback and refused patches in a bare
`ubuntu:24.04` container (`tools/ship/ship_smoke.sh`), and the tag-triggered
Release job that publishes the package, symbols and attestation, are disabled
(`if: false`) since #954. Run `ship_smoke.sh` locally for the same checks; the
Windows job still builds and smokes the Windows package.

### Windows

The same commands work on Windows with `--platform windows-x64`
(`build_release.sh` runs under Git Bash; set `PYTHON=python` if `python3` is
not on the path). Configure the MSVC build with
`-DAETHER_MSVC_RELEASE_PDB=ON` so Release links with `/DEBUG` and writes
`.pdb` files.

    build_release.sh --build build --out dist --platform windows-x64
    python aether_ship.py install --archive AETHER-01-windows-x64.zip --sums SHA256SUMS.txt --dest "%LOCALAPPDATA%\Games\AETHER-01"
    "%LOCALAPPDATA%\Games\AETHER-01\AETHER-01.exe" --headless --frames 60 --report

The differences from Linux:

- The package, symbols archive and patch are `.zip` files (no Unix modes or
  owners, so they stay byte-identical across machines).
- The player is `AETHER-01.exe` at the package root, next to its DLLs and
  `Paks/`. There is no shell launcher; the manifest's `launcher` is the exe.
  `runtime_dependencies` lists the DLLs it imports that the package doesn't ship.
- `-symbols.zip` holds the `.pdb` named by each binary's CodeView (RSDS)
  record, in symbol-store layout (`aether_player.pdb/<GUID><age>/aether_player.pdb`),
  so the unzipped folder works as a symbol path in Visual Studio or WinDbg.
  `SYMBOLS.json` records each exe/DLL with its PDB GUID and age. `package`
  reads the GUID from the PDB info stream and the age from the DBI stream, and
  refuses a PDB that doesn't match the exe. `check-symbols` repeats that check
  against the installed binaries. A DLL with no `.pdb` (third-party) ships
  without symbols and a warning.
- The install is switched with folder renames (`os.replace`), never links. If
  the game is running, or something else holds a file in the install open,
  Windows refuses the rename: `apply` and `rollback` then stop with
  "a file in it is in use" and leave the install as it was. If it fails between
  the two renames, the next `apply` or `rollback` finishes the switch.

The Windows CI job builds this package as `AETHER-01-windows-x64-ship.zip`
(the existing `AETHER-01-windows-x64.zip` from `tools/package_aether01.ps1` is
unchanged). It runs the same `ship_smoke.sh` install, launch, patch, rollback
and refused-patch checks natively. The tag-triggered Release job that would add
the package, symbols and manifest to `SHA256SUMS.txt` and the attestation is
disabled since #954. The Windows game package is not Authenticode-signed; that
stays the separate, optional `windows-sign-release` job.

### macOS

`--platform macos-arm64` (Apple Silicon) packages an app bundle. Build
`RelWithDebInfo` (the dSYM needs the debug map) and have the Xcode command-line
tools installed (`dsymutil`, `strip`, `install_name_tool`, `codesign`); the
install, verify, patch and rollback half still needs only `python3`.

    build_release.sh --build build --out dist --platform macos-arm64
    python3 aether_ship.py install --archive AETHER-01-macos-arm64.tar.gz --sums SHA256SUMS.txt --dest ~/Games/AETHER-01
    ~/Games/AETHER-01/AETHER-01.app/Contents/MacOS/AETHER-01 --headless --frames 60 --report
    open ~/Games/AETHER-01/AETHER-01.app

The differences from Linux:

- The package is still a `.tar.gz` (it keeps the executable bits) with one top
  folder, which holds `AETHER-01.app`, the notices, `licenses/` and
  `GAME_MANIFEST.json`. Install it as a folder and keep the bundle inside it:
  `verify`, `apply` and `rollback` work on that folder (`<dir>.previous`,
  `<dir>.staging` as on Linux), not on the bundle alone.
- Inside the bundle: `Contents/MacOS/AETHER-01` (the stripped player; it is the
  manifest's `launcher`), `Contents/Info.plist`, `Contents/Resources/Paks/`
  (the player looks in `../Resources/Paks` next to its executable on macOS),
  and `Contents/Frameworks/` with every non-system dylib the player loads.
- `package` reads the player's Mach-O load commands itself (pure Python,
  thin or fat): `LC_LOAD_DYLIB` (and weak/re-export/lazy/upward variants),
  `LC_RPATH`, `LC_ID_DYLIB` and `LC_UUID`. Libraries outside `/usr/lib` and
  `/System` (Homebrew's `libvulkan.1.dylib`, for example) are resolved
  through `@rpath`/`@loader_path`/`@executable_path`, copied into
  `Frameworks/` (transitively), and renamed `@rpath/<file>`. Build-machine
  rpaths are deleted and `@executable_path/../Frameworks` is added. When the
  Vulkan loader is bundled, MoltenVK is bundled too (found through
  `VK_ICD_FILENAMES`/`VK_DRIVER_FILES` or Homebrew's `MoltenVK_icd.json`), with
  its ICD manifest in `Contents/Resources/vulkan/icd.d/`, a folder the loader
  searches inside app bundles. Packaging fails if anything still loads a
  library from outside the bundle. `runtime_dependencies` lists the system
  libraries and frameworks it loads, and the manifest's `binaries` list every
  Mach-O in the bundle with its `LC_UUID`.
- Symbols: `dsymutil` writes `<UUID>/AETHER-01.dSYM` before the player is
  stripped with `strip -S -x`. `-symbols.tar.gz` holds the dSYM and
  `SYMBOLS.json`. `package` and `check-symbols` compare the binary's `LC_UUID`
  with the UUID of the dSYM's DWARF Mach-O, and `check-symbols` also checks
  every bundled dylib's UUID against the manifest. In lldb, use
  `target symbols add <UUID>/AETHER-01.dSYM`.
- `strip` and `install_name_tool` invalidate the linker's signature, and arm64
  refuses to run unsigned code, so every Mach-O is re-signed ad hoc
  (`codesign --force --sign -`, no identity, deterministic).
- APFS is case-insensitive by default: manifests already refuse two paths that
  differ only by case, and nothing in the install relies on case.

**CI status (2026-12-10):** the macOS CI job, which builds
`AETHER-01-macos-arm64.*`, runs the same `ship_smoke.sh` natively (with the
Homebrew Vulkan driver environment unset), does the release assembly dry run and
uploads `aether01-macos-arm64-ship`, is disabled since #954. On a tag the Release
job (also disabled since #954) would add the package, symbols and manifest to
`SHA256SUMS.txt`, the attestation and the published assets. Until the lanes
return, run these steps locally.

Not covered yet: the app is not signed with a Developer ID or notarized (the
repository has no Apple signing secrets). A downloaded copy carries the
`com.apple.quarantine` attribute, and Gatekeeper blocks it ("cannot be
opened"). Right-click > Open, or `xattr -dr com.apple.quarantine
~/Games/AETHER-01`, lets it run. Installing with `aether_ship.py` from a
quarantined archive doesn't copy the attribute, since Python extracts the
files itself. Patching changes files in `Contents/Resources`, which would
break a sealed (Developer ID) signature; a signed release would need to be
re-signed after each patch, or keep its paks outside the bundle. Only arm64
is built (no x86_64 or universal binary).

## Verifying an engine download

Each GitHub release lists `SHA256SUMS.txt` and `RELEASE_MANIFEST.json` next to the zips. Every file also carries a
signed build-provenance attestation, which shows it was built by this repository's CI from the tagged commit. The
tag-triggered Release job that produces these assets is disabled since #954, so this applies to releases made while
it runs (and to the older ones it produced):

```sh
sha256sum -c SHA256SUMS.txt                                   # the zips match the published sums
gh attestation verify AetherEditor-windows-x64.zip --repo rithymeth/game-ngine
```

The Windows executables are not Authenticode-signed yet (`"signed": false` in the manifest), so Windows SmartScreen
may warn the first time you run them.
