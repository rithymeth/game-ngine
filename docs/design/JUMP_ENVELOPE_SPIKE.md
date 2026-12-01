# Jump Envelope: timing R&D spike

Jump Proof answers, "Did one recorded route reach its target in this package?"
Jump Envelope asks, "How much earlier or later can I press this button, and
did the new package lose any of that margin?"

This experiment shifts one digital key's press and release together, leaving
its hold duration and all other inputs intact. It takes a bound Jump Proof
recording, runs integer offsets against an existing packaged player, and can
repeat the same sweep on a candidate package. Each trial gets a fresh user
directory. The original offset runs twice and must produce the same path
and outcome. Samples whose shifted events fall outside the route or hit a
neighboring event for the same key are skipped, not counted as misses.

## Try it

Capture a bound route as described in the 2D manual, then choose a digital
button and its zero-based press frame. Use only packages you trust; this
command executes each player.

~~~sh
python3 tools/jump_envelope.py \
    --player Before/MyGame --candidate After/MyGame \
    --route recorded.json --key Space --press-frame 4 \
    --radius 3 --output jump-envelope.json
~~~

Leave out the candidate for a single-package experiment. Offsets are fixed
simulation frames; at 60 Hz, one frame is about 16.7 ms. A contiguous window
of [-2, 2] means offsets -2, -1, 0, +1 and +2 passed, not that other jumps
or routes were verified. A null window means offset zero missed. The receipt
retains individual verdicts and final positions, plus lost/gained passing
offsets when comparing two packages. Exit 0 means the experiment completed,
not that the candidate preserved its timing margin. An error exits 2 and
does not publish a receipt.

### Opt-in release gate

For two packages, add --require-preserved-offsets to fail a release check if
any sampled passing baseline offset becomes a miss. A gain at another offset
does not cancel the loss. Exit 5 means a regression; the diagnostic JSON is
still written. Exit 0 means no observed loss under this policy. A missing
candidate, a reference route that misses at offset zero, or a sweep with no
valid shifted offsets exits 2 without a receipt. Skipped offsets are not
coverage. Without the gate flag, the report remains informational.

### Reproduce a reported loss

Add --capture-evidence to bind the result to the SHA-256 of the player,
PackageManifest.json, and Paks/Game.apak in each package before and after
the sweep. Missing or changed evidence files fail the command. This is not
a full package signature: it does not inventory DLLs, operating-system state,
or changes that occur and reverse between the two reads.

The receipt includes the normalized reference route and, on an A/B loss,
the nearest lost timing as evidence.nearest_lost_replay.route. Save that
object as a JSON file and pass it to either package's --jump-proof command
with a fresh --user-dir. If two losses are equally near, the earlier offset
is chosen. The accompanying divergence records the first 1-based simulation
frame where either X or Y differs by more than 0.01 world units, with both
positions. If only the target verdict changes within that tolerance, the
first frame is null: the timing loss still counts, but the report does not
invent a visible split. Evidence capture is optional because it reads the cooked archive
twice and includes the recorded inputs in the report.

### Review a timing map

Turn an existing report into a static, shareable SVG without opening the
engine or rerunning the players:

~~~sh
python3 tools/jump_envelope_map.py jump-envelope.json --output timing-map.svg
~~~

The map highlights offset zero and labels each timing as kept, lost, gained,
missed, or not tested. A skipped timing is never displayed as a miss. The
first path split, when captured, appears above the rows. Keep the JSON for
replay and package fingerprints; the map is a review aid, not a new test.

### Open the lost timing on the level

Add --include-tilemap-overlay together with --capture-evidence and --candidate
when running Jump Envelope. If a timing is lost, the receipt contains both
paths for the nearest lost timing. Extract the overlay without rerunning:

~~~sh
python3 tools/jump_envelope_map.py jump-envelope.json --tilemap-overlay --output lost-jump.json
~~~

Open the matching tilemap in Tools > 2D > Tilemap, then load the JSON under
Jump Proof overlay. The blue and orange paths are the baseline and candidate
for the same shifted input. A missing split marker means the paths did not
diverge past the position tolerance; the pass-to-miss verdict still applies.
This is path comparison, not proof that a specific tile caused the loss.
There is no overlay to extract when no timing was lost.

## Prior art and what we would ship differently

- [Unity InputEventTrace](https://docs.unity3d.com/Packages/com.unity.inputsystem@1.4/api/UnityEngine.InputSystem.LowLevel.InputEventTrace.html)
  records and replays input.
- [Unreal Gauntlet](https://dev.epicgames.com/documentation/en-us/unreal-engine/running-gauntlet-tests-in-unreal-engine)
  runs automation on packaged builds.
- [Godot input injection](https://docs.godotengine.org/en/latest/tutorials/inputs/inputevent.html)
  is a building block for scripted input tests.
- [Celeste Frame Checker](https://gamebanana.com/mods/703842) already
  automates input-window experiments in a specific game.

The distinctive product direction is one engine-provided workflow for
capturing a route and comparing its timing margin across real packages
without writing a bespoke test for each project. This is not a claim that
timing sweeps themselves are new or that no third-party implementations exist.

## Run the native 2D smoke

From this source checkout, point the existing smoke script at an installed
distribution containing the Aether command-line tools and player:

~~~sh
python3 tools/ci/test_packaged_project.py /path/to/aether-tools --template platformer_2d --jump-envelope
~~~

For a headless build, substitute the script's --headless-build-tools option
and its six executable paths. The smoke creates its own 2D project and two
temporary packages and applies the existing single-tile regression. It checks
two timings: frame 225, which passes only on the baseline, and frame 226,
which passes on both packages but loses the one-frame-earlier baseline
timing. In both cases the report must identify the loss, tie it to different
cooked archives, and reproduce it by replaying the exported route directly
on both players.

Headless desktop builds on non-Windows hosts with tests, Python and
scripting enabled also run the native timing check as part of the
`packaged_project_headless_platformer_2d` CTest:

~~~sh
ctest --test-dir build -R '^packaged_project_headless_platformer_2d$' --output-on-failure
~~~

This verifies cooked Shipping packages and replay in real players, not
graphical rendering. It does not enable any CI workflow; the installed
distribution command above is still opt-in.

## Evidence and next gate

CTest runs the Jump Envelope and map-tool suites when Python is available
in a supported desktop build. The stand-in player suite uses POSIX executable
scripts, so CTest reports it as skipped if none of its cases can run.
Run it directly on POSIX with `python3 tools/ci/test_jump_envelope.py`.
The stand-in has a deliberately narrower candidate window and tests the CLI,
independent profiles, verdict checks and reports, not Aether physics. Use the
separate native package smoke above to verify replay against actual players
on the platforms you intend to ship. Multi-input perturbations, player skill
and general level playability are outside the spike.
