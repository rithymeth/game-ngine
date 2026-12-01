# Aether Editor: UI design specification

This is the design reference for every editor panel. It expands the design
system summary in [ROADMAP.md Phase 7](../ROADMAP.md) into exact values,
component specs and behavior rules, so panels built by different people
look and behave the same.

Contents:

1. Design principles
2. Design tokens (color, type, spacing, radius, motion)
3. Iconography
4. Layout and docking
5. Component library
6. Panel specifications
7. Interaction rules (selection, drag and drop, focus, editing)
8. Feedback: states, notifications, progress, errors
9. Accessibility requirements
10. Plan for splitting `editor/main.cpp`

---

## 1. Design principles

1. **The viewport is the hero.** Panels frame the scene; they never cover
   it by default. The existing default layout already avoids overlap; keep
   that as a rule.
2. **One way to do a thing, everywhere.** Asset fields, color pickers,
   search bars and confirmations use the same widget in every panel.
3. **Everything is undoable, so confirmations are rare.** Only ask for
   confirmation when an action can't be undone (deleting files on disk,
   discarding unsaved changes, overwriting a build). One user action is one
   undo step: deleting, duplicating or pasting several entities, or dragging
   a multi-selection with the gizmo, undoes as a whole.
4. **Show state, don't hide it.** Unsaved changes, compile errors,
   overridden prefab values and PIE mode are always visible.
5. **Keyboard reachable.** Every action has a name in the command
   palette; common actions have shortcuts (see
   a retired planning doc (removed)).
6. **Beginners first, experts not slowed down.** Sensible defaults, empty
   states that explain what to do, and tooltips on every control. Experts
   get shortcuts, the command palette, and dense mode.

---

## 2. Design tokens

All colors, sizes and timings live in `editor/src/ui/Theme.h` as named
tokens. Panels reference tokens (`theme.color.accent`), never literal
values. `ApplyFriendlyEditorStyle()` in today's `editor/main.cpp` becomes
`Theme::Apply(ThemeId)`.

### 2.1 Color: dark theme (default)

| Token | Hex | Use |
|---|---|---|
| `bg.app` | `#16171A` | behind docked panels, empty dock space |
| `bg.panel` | `#1E1F22` | panel body |
| `bg.panel.alt` | `#232428` | alternating table rows, inset areas |
| `bg.header` | `#2B2D31` | panel title bars, table headers, node bodies |
| `bg.input` | `#111214` | text fields, sliders, dropdowns |
| `bg.hover` | `#2F3136` | hovered rows and buttons |
| `bg.active` | `#35373C` | pressed buttons |
| `border.subtle` | `#2E3035` | separators |
| `border.strong` | `#43464D` | input outlines, focused panel edge |
| `text.primary` | `#E6E7EA` | main text |
| `text.secondary` | `#A6A9B0` | labels, hints |
| `text.disabled` | `#62666E` | disabled controls |
| `accent` | `#4C8DFF` | primary buttons, selection, focus ring |
| `accent.hover` | `#6BA1FF` | |
| `accent.muted` | `#1F3A66` | selection background in lists |
| `success` | `#3FB950` | compile OK, saved |
| `warning` | `#D29922` | warnings |
| `error` | `#F85149` | errors, destructive buttons |
| `info` | `#58A6FF` | info toasts |
| `pie.border` | `#3FB950` | 2 px viewport border while playing |
| `pie.paused` | `#D29922` | border while PIE is paused |
| `prefab` | `#5AA9E6` | prefab icons and override bars |
| `axis.x / y / z` | `#E5484D` / `#46A758` / `#3E63DD` | gizmos, vector field labels |

### 2.2 Color: light theme

| Token | Hex |
|---|---|
| `bg.app` | `#E9EAEE` |
| `bg.panel` | `#F6F7F9` |
| `bg.panel.alt` | `#EEF0F3` |
| `bg.header` | `#E1E4E9` |
| `bg.input` | `#FFFFFF` |
| `bg.hover` | `#E4E7EC` |
| `border.subtle` | `#D5D9E0` |
| `border.strong` | `#B5BBC6` |
| `text.primary` | `#1C1E22` |
| `text.secondary` | `#5A606B` |
| `accent` | `#2F6FEB` |
| `accent.muted` | `#D6E4FF` |
| `success` / `warning` / `error` | `#1A7F37` / `#9A6700` / `#CF222E` |

Every text/background pair must meet **WCAG AA contrast (4.5:1)** in both
themes. A unit test checks the token table.

### 2.3 Typography

| Token | Font | Size | Use |
|---|---|---|---|
| `font.ui` | Inter | 15 px | default UI text |
| `font.ui.small` | Inter | 13 px | tooltips, status bar, table meta |
| `font.ui.bold` | Inter SemiBold | 15 px | section headers, selected tabs |
| `font.title` | Inter SemiBold | 18 px | dialog titles, welcome screen |
| `font.mono` | JetBrains Mono | 14 px | console, code editor, numeric readouts |
| `font.icon` | Lucide (merged into atlas) | 16 px | icons inline with text |

- All sizes scale by `ui_scale` (user setting, 75–200%) × monitor DPI
  factor. The font atlas rebuilds when the scale changes.
- Numbers in tables use tabular figures so columns line up.

### 2.4 Spacing, size and radius

| Token | Value | Use |
|---|---|---|
| `space.1` | 4 px | icon-to-label gap |
| `space.2` | 8 px | panel padding, default gap |
| `space.3` | 12 px | between groups |
| `space.4` | 16 px | dialog padding |
| `row.height` | 26 px (22 px in dense mode) | list rows, property rows |
| `toolbar.height` | 36 px | main toolbar |
| `input.height` | 24 px | text fields, dropdowns |
| `radius.small` | 3 px | inputs, buttons |
| `radius.medium` | 6 px | cards, thumbnails, nodes |
| `radius.large` | 10 px | dialogs, toasts |
| `label.column` | 38% of panel width (min 90 px, max 220 px) | property label column |

### 2.5 Motion

| Token | Value | Use |
|---|---|---|
| `motion.fast` | 80 ms ease-out | hover, press |
| `motion.normal` | 150 ms ease-out | expand/collapse, toast in |
| `motion.slow` | 250 ms ease-in-out | panel slide, camera focus (F) |

When the user turns on **reduced motion**, all animations become instant
and the exec-wire animation in Blueprint debugging becomes a static
highlight instead.

---

## 3. Iconography

- One icon set only (Lucide, MIT license), 16 px grid, 1.5 px stroke.
- Every asset type has a fixed icon **and** a fixed color bar in the
  Content Browser:

| Asset type | Icon | Color bar |
|---|---|---|
| Scene | map | `#8B949E` |
| Prefab | box | `#5AA9E6` |
| Blueprint | workflow | `#4C8DFF` |
| Mesh | shapes | `#3FB950` |
| Material / Material Instance | palette | `#3FB950` / `#7EE787` |
| Texture | image | `#E5484D` |
| Animation clip / graph | footprints / git-fork | `#D29922` |
| Sound | volume-2 | `#BC8CFF` |
| Widget (UI) | layout | `#F778BA` |
| Script (Luau) | file-code | `#79C0FF` |
| Input Action / Mapping | gamepad-2 | `#FFA657` |
| Data Table / Struct / Enum | table / braces / list | `#8B949E` |

- Entity icons in the Hierarchy come from the entity's "most important"
  component (camera, light, mesh, audio, and so on), falling back to a
  plain dot.

---

## 4. Layout and docking

### 4.1 Default layout

The default layout proportions (at 1920×1080):

| Region | Size | Panels (tabs) |
|---|---|---|
| Top | 24 px menu bar + 36 px toolbar | — |
| Left | 18% width | Hierarchy \| Place Actors |
| Center | remaining | Viewport (tabs: Viewport 1, plus opened asset editors) |
| Right | 22% width | Inspector \| World Settings |
| Bottom | 26% height | Content Browser \| Console \| Output \| Messages |
| Status bar | 22 px | — |

### 4.2 Layout presets (Window > Layout)

- **Default**, as above.
- **Level design:** larger viewport, Content Browser as a drawer
  (Ctrl+Space) instead of docked.
- **Scripting:** Blueprint/code editor in the center, viewport small at
  top-right, Output large.
- **Animation:** asset viewer center, timeline bottom, Details right.
- **Two monitors:** viewport maximized on one monitor, all panels on the
  other (uses ImGui multi-viewport). Not offered yet: the shell does not
  enable multi-viewport.

Users can save their own layouts. Layouts are stored per project in
`Saved/Layouts/*.ini` (the per-user config folder when no project is open).
**Reset Layout** always restores Default.

As implemented, the shell owns three windows and docks them; no tool is
docked as a window of its own, so choosing one only changes what "Editor"
shows:

| Window | Contents |
|---|---|
| Workspaces (a strip above the toolbar, not a dock) | World, Script, Blueprint, Animation, AI, Audio, UI, Material, Sequence, Network and Profiler, each an icon and its name, the tool's category color on the icon; the active one is a lit pill with an accent underline. A click opens that workspace's tool in Editor. |
| Tools | The search box and every tool by category, each row one line: a category-colored badge and the name. The sentence saying what it is for is the hover tooltip, so a narrow column does not cut it off. |
| Editor | The selected tool's name, category and description, a **Pop out** button, and the tool itself. |
| Debug | Console and Profiler as tabs. |

The menu bar is the concept's first row. The shell draws the **AETHER** mark at
its left, then File, Edit, Asset, Actor, Tools, View, Window and Help (the
workspace fills each from its command table), and the search box at its right
end: `EditorWorkspace::DrawCommandSearch`, the concept's "Search commands,
assets... Ctrl K". That box and the command palette's own field edit one
string, so what is typed in one shows in the other: a click in the box opens
the palette, Ctrl+K or Ctrl+Shift+P opens it with the keyboard in the
palette's field, and closing the palette clears the text. The palette window
does not take focus as it appears (`ImGuiWindowFlags_NoFocusOnAppearing`),
because a window grabbing the keyboard on the frame it appears takes it from
the box that just opened it. A field inside the menu bar's menu layer cannot
take the keyboard from `SetKeyboardFocusHere`, which is why Ctrl+K focuses
the palette's field rather than the box. `LastCommandSearch()` reports the
box's rectangle; `EditorWorkspace_TheMenuBarSearchOpensThePalette` clicks it
and types, and `EditorWorkspace_OpeningThePalettePutsTheKeyboardInTheSearchBox`
checks the Ctrl+K path.

Beside the mark the bar names the project and its save state, and past the
search box sits the user's avatar, as the concept draws both.
`EditorWorkspace::DrawProjectChip` draws the project's file stem in the bar's
text colour, then a dot that is green while the active document is saved and
amber once it has changes, then "All changes saved" or "Unsaved changes" in
the muted colour -- the same `IsDirty` flag the toolbar's breadcrumb reads, so
the two cannot disagree. It is display only, as in the concept: the invisible
button behind the text gives it a rectangle (`LastProjectChip`) without
pretending a click does something. `DrawUserAvatar` draws the initials in a
slate circle (`LastAvatar`); they are the first letters of the OS user name
("Ada Lovelace" gives AL, a single "ada" gives AD) unless a host or a test
calls `SetUserInitials`. `EditorWorkspace_TheMenuBarNamesTheProjectAndItsSaveState`
checks the words against the project and the clean document, the change to
"Unsaved changes" after an edit, and that the avatar sits to the chip's
right.

The workspace strip is the concept's second row: a full-width bar between the
menu bar and the main toolbar (the window is `Workspaces`, drawn by
`EditorWorkspace::DrawWorkspaceStrip`). Its icons are drawn, not loaded (`DrawWorkspaceGlyph`:
a globe, a page of code, connected nodes, a play head, a chip, a speaker, a
window, a sphere, a film strip, network nodes and a bar chart), and each tab
opens one tool — the same tools the rest of the editor lists, so nothing can
drift. The strip's tabs report their rectangles (`WorkspaceTabs`), the active
one is read back from the open tool (`ActiveWorkspace`), and clicking uses
`SelectWorkspace`; a headless test clicks a tab at its rectangle.

The strip's right end is the concept's **Play**: a green chip while editing
with a grey **Simulate** beside it, Pause (amber) while playing, Resume when
paused, with Step and Stop beside it while the game runs, and the backend's
name after a divider. The chips are the open document's own calls
(`PlaySession`), and their rectangles are reported by `WorkspaceStripPlays`,
so a headless test clicks them the way a person does. Simulate runs the game
but leaves the viewport's camera under the editor's control (see 6.2).
A narrow window drops the right end rather than drawing it over the tabs.

The strip's **World** tab is the level editor, so it opens the Scene tool,
which lays out the concept's centre: the hierarchy, the Scene View and the
Inspector side by side, the viewport taking the room the two side columns
leave (`ScenePanel::SetSceneView`; the rectangles are reported by
`ScenePanel::LastLayout`). A project with no remembered tool opens on it, so
the first screen is the scene rather than an asset editor. The standalone
**Scene View** tool keeps its toolbar row for a full-width viewport; the
embedded one draws the picture and its chips only.

The four built-ins differ in where the Debug dock goes: Default and Level
design put it in a strip along the bottom (22–30% height), Scripting puts it
large on the right, Animation along the bottom; Tools is a 300 px column on
the left in all of them. A tool's **Pop out** (or its list context menu)
gives it a window of its own, which docks wherever the user drops it — that
is opt-in per tool, not a default right-hand stack.

A saved layout is exactly the ini text ImGui already writes for its own
settings, captured with `SaveIniSettingsToMemory` and applied with
`LoadIniSettingsFromMemory`, so the docking tree needs no second format.
Window > Layout lists the built-ins first (marked "(custom)" when a saved
file of that name exists) and the saved layouts after them, then Save Layout
As... and Reset to Default. A file saved under a built-in name wins when that
name is chosen; Reset to Default ignores it and rebuilds the built-in. The
chosen name is remembered with the open tool in `editor_layout.json`, and
panel positions stay in `editor_panels.ini` beside it. An ini from before
Tools and Editor existed (it names "Editors" or "Terrain") is renamed to
`editor_panels.ini.old` once and the default arrangement rebuilt, so the new
windows never open floating; a saved layout of that vintage is ignored the
same way.

### 4.3 Document tabs

- The open documents are tabs on their own strip under the main toolbar. The
  scene is the first; an asset editor's document joins when it is opened, and
  opening it again focuses its existing tab instead of opening a second copy.
  Today the scene is the only built document, so the strip has one tab; the
  other asset documents join the contract in Stage 6 of the parity audit.
- The active tab is drawn in the active-button color. A tab shows the
  document's display name, with a filled dot drawn beside it while it has
  unsaved changes.
- Middle-click closes a tab (and asks to save first when it is dirty); the
  right-click menu has Close and Close Others, which keeps the chosen tab and,
  while another document has unsaved changes, refuses rather than guessing. The
  last tab always stays open: its document still exists, and an empty strip
  would leave the toolbar and quit prompt with nothing to mean.
- The close prompt offers *Save and close*, *Close without saving* and *Cancel*;
  a save that fails leaves the prompt up with the reason.
- A tab reads its document through `core/editor_document.h`
  (`EditorDocument`: path, display name, kind, dirty state, undo history
  and save), not through the panel that draws it. Activating the scene's tab
  brings the Scene tool back. `SceneDocument` is the first adopter; the other
  asset documents follow in Stage 6 of the parity audit.

---

## 5. Component library (`editor/src/ui/`)

Each widget is one function with consistent parameters. Signatures are
shown for the main ones.

### 5.1 Property rows

```cpp
// Two-column row: label (with tooltip) on the left, widget on the right.
// Returns true when the value changed this frame; begins/ends an undo
// transaction automatically (drag start → end = one undo step).
bool ui::Property(const char* label, f32& value, const PropertyOptions& opt = {});
bool ui::Property(const char* label, Vec3& value, const PropertyOptions& opt = {});
bool ui::Property(const char* label, bool& value, const PropertyOptions& opt = {});
bool ui::PropertyEnum(const char* label, const reflect::EnumInfo&, i64& value);
bool ui::PropertyColor(const char* label, Vec4& rgba, bool hdr = false);
bool ui::PropertyAsset(const char* label, AssetRef& ref, AssetTypeId filter);
```

Behavior rules for every property row:

- **Label:** `text.secondary`, truncated with ellipsis, full name in the
  tooltip together with the field's `Meta::tooltip`.
- **Numbers:** drag horizontally to scrub (Shift = 10× faster, Alt = 10×
  slower), double-click to type. Typing accepts math expressions
  (`2*pi`, `+=5`). Units show greyed out after the number (`1.5 m`).
- **Vectors:** three fields labeled X/Y/Z with the axis colors as a 2 px
  left bar; a lock icon for uniform scale.
- **Rotations:** a quaternion field is presented as three Euler drags in
  degrees (X pitch, Y yaw, Z roll, turned about Y, then X, then Z -- the
  order the scene cameras use) and written back as the quaternion, so the
  file and every consumer still see a rotation.
- **Reset:** a small ↺ icon appears on hover when the value differs from
  its default; clicking it resets to default.
- **Prefab override:** a 3 px `prefab`-colored bar at the left edge and a
  bold label. Right-click shows *Revert to Prefab* and *Apply to Prefab*.
- **Multi-selection with different values:** shows `—` instead of a
  number. Editing sets all of them.
- **Read-only:** `text.disabled`, not editable, but selectable and
  copyable.

### 5.2 Asset field

```
┌──────────────────────────────────────────────┐
│ [thumb]  T_Brick              [🔍] [↗] [✕]    │
└──────────────────────────────────────────────┘
```

- Accepts drag and drop from the Content Browser. The field highlights
  with an accent outline if the dragged asset type fits, and a red outline
  if it doesn't.
- 🔍 opens a searchable picker popup filtered to the allowed type, with
  thumbnails. ↗ shows the asset in the Content Browser. ✕ clears it.

### 5.3 Buttons

| Variant | Look | Use |
|---|---|---|
| Primary | `accent` fill, white text | the one main action in a dialog (Create, Save, Package) |
| Secondary | `bg.header` fill | other actions |
| Ghost | no fill until hover | toolbar icon buttons |
| Destructive | `error` text (fill on hover) | Delete, Discard |
| Toggle | Ghost with `accent.muted` fill when on | snapping, view options |

Icon-only buttons always have a tooltip with name and shortcut
("Translate (W)").

### 5.4 Other common widgets

- `ui::SearchBar(buffer, hint)`: magnifier icon, clear button, Ctrl+F
  focuses it. Fuzzy matching, highlighting the matched characters.
- `ui::Toolbar` / `ui::ToolbarButton` / `ui::ToolbarSeparator`.
- `ui::TreeRow`: used by Hierarchy, Content Browser folders, and bone
  lists; supports rename-in-place (F2), drag handles, and an eye (visibility)
  and lock toggle on the right.
- `ui::Dialog` / `ui::ConfirmDialog(title, message, confirm_label, danger)`:
  modal, Enter confirms, Esc cancels, the destructive button is never the
  default. This replaces today's `Confirm Delete` popup.
- `ui::Toast(kind, message, action = {})`: see §8.
- `ui::EmptyState(icon, title, body, button)`: see §8.
- `ui::Curve(curve&)`: inline mini curve with a click to open the full
  curve editor.
- `ui::Gradient(gradient&)`: color stops bar.
- `ui::KeyCapture(binding&)`: "Press a key…" for input and shortcut
  rebinding.

---

## 6. Panel specifications

### 6.1 Main toolbar

One row under the menu bar, drawn by the workspace (not the shell), left to
right:

- Save, Undo, Redo. Each is the command table's entry: the enabled state and
  the chord in the tooltip come from the registry, and Undo's tooltip names
  what it would undo.
- The Scene View's transform tools, in the concept's row-3 order: Move,
  Rotate and Scale as drawn icons at the left (arrow cross, arc, box), then
  the view's own dropdowns -- "Perspective" (Projection and the Top/Front/Side
  presets), "Lit" (the view mode) and "Show" (Grid/Gizmos/Bounds/Helpers/
  Collision) -- then World/Local, Pivot/Centre and Snap with the step for the
  current mode. These are the same `ViewportTools` and `SceneViewPanel` the
  Scene View drives, so W/E/R/Q/P, the icons and the picture's chips cannot
  disagree; a click in either place is the same change. The icons and the
  dropdown chips record their rectangles (`LastModeIcons`, `LastLookControls`)
  so a test clicks one by position instead of by guessed pixel.
- Play controls live on the workspace strip above, where the concept puts them
  (a green chip, Simulate beside it while editing, Pause/Resume, Step and
  Stop); the toolbar has none, so the two rows cannot disagree and neither is
  a second copy of the other.
- Build and Package, and Settings (Preferences).
- The breadcrumb at the right end, the concept's "Game / Ironvale / Main
  World": `Game / <project> / <open document>` from `Breadcrumb()`, with a dot
  that is green once the scene is saved and amber while it has changes, then
  "World saved" or "Unsaved changes". Text, not a button -- Save is the
  action.

When the Scene View stands on its own, its toolbar row draws the same parts
in the same order (`DrawModeIcons`, `DrawLookToolbar`, `DrawSpaceAndSnap`),
so the shell's row 3 and the view's row cannot drift apart.

The current scene is not chosen here: the toolbar acts on the focused
document -- the active tab's -- which is the scene today and becomes whichever
asset editor is focused once those documents adopt the contract in Stage 6.

### 6.2 Viewport

- **In-picture controls:** as in the concept, the picture carries its own
  chrome as small dark, rounded chips. Along the top left: the viewport's
  name ("Viewport 1"), the projection (Perspective/Orthographic), the view
  mode (Wireframe/Lit/Unlit/Normals), the gizmo's tool (Move/Rotate/Scale)
  and Show, each choice with a caret.
  Along the top right: the gizmo's space (Local/World), the snap step for
  the current tool ("Snap 1 m", "Snap 15 deg", "Snap 0.1", "Snap off") and
  the grid ("Grid on"/"Grid off"). Along the bottom left, the selection
  ("BP_Player · Selected", or "Nothing selected"). With nothing selected the
  picture also says how to start: click an object or its name, right-drag to
  look, WASD to fly. Along the bottom right,
  the scene's counts ("24 entities · 88 draw calls · 123456 triangles ·
  GPU 2.4 ms · 120 FPS"),
  where the draw count, the triangle count and the GPU time appear only
  when the shaded picture reports them and a wireframe picture reads "24
  entities · 120 FPS". In PIE the row is the game's: after the frame's CPU
  time come the script callbacks' own time ("script 0.4 ms"), the physics
  bodies and the live script instances ("24 entities · 88 draw calls ·
  123456 triangles · GPU 2.4 ms · CPU 3.1 ms · script 0.4 ms · 12 bodies ·
  3 scripts · 120 FPS"). The
  text is kept in `SceneViewPanel::LastStatsText` for a test or a host.
  An interactive
  chip acts on the click and never passes it to the picture, so clicking the
  projection chip cannot also select or move what is behind it; hover
  highlighting and the hover pick are suppressed over chips the same way.
  The chips record their rectangles (`SceneViewPanel::LastChrome`) so tests
  can click one by position instead of by guessed pixel.
  When the Scene tool embeds the view between its hierarchy and Inspector
  (`SceneViewPanel::Draw(..., with_toolbar = false)`), the view draws without
  its separate toolbar row, which the narrower centre column cannot hold:
  the chips and the W/E/R keys carry those controls there.
- **Selection outline:** 2 px `accent` outline around selected meshes;
  hovered objects get a 1 px `text.secondary` outline.
- **Grid:** endless fading grid on the XZ plane around the camera target,
  1 m minor / 10 m major lines at normal zoom; when a metre would be
  closer than 10 px the spacing steps up by tens (10/100 m, then 100/1000 m)
  so it stays readable, and each line fades to nothing at the grid's radius,
  so there is no edge. The X and Z axes are coloured and labelled near the
  origin.
- **View modes:** the picture's mode chip cycles Wireframe (boxes over the
  grid; the default, and the only look in a build without a graphics device)
  and a picture from the real renderer: Lit, Unlit (each surface's base colour, no
  light on it) and Normals (the world-space normal as a colour). A shaded
  picture runs the open scene in-process with the Scene View's own camera, at
  up to 30 fps with the world frozen; edits show as they are made, the
  project's models being cooked the first time a shaded look is chosen. Over
  a picture only the selected and hovered entities are boxed, so the lit
  scene shows through.
- **Entity identity:** a box is drawn in its entity kind's colour, the
  same as the hierarchy badge (`EntityKindColor`: camera blue `#619EEB`,
  light amber `#F2CC4D`, model teal `#52C2B3`, particles orange, audio
  violet, UI pink, physics green, script tan, volume indigo, other grey).
  Every kind except a model also gets a small screen-space icon at its
  origin — a camera body and lens, a sun, a speaker, a page, sparks — and
  its name, selected or not, so a camera, a light and a player are told
  apart without clicking. A legend at the top right lists the kinds the
  scene contains. All of this is under Helpers.
- **Cameras and lights draw what they do:** a camera draws its frustum, four
  rays out to 2.5 units with the far rectangle sized by its vertical field of
  view (a fixed box when orthographic), and a tick up its up axis; a point light three
  rings at its range; a spot light a disc at its range, sized by the outer
  angle, with four spokes; a directional light an arrow along its direction
  with four barbs and a small ring. The values come from the components, so
  changing a range or a field of view in the Inspector changes the drawing.
  The kinds are matched by their reflected component names, which keeps the
  portable editor free of renderer linkage. Under Helpers.
- **Show flags:** the Show popup toggles the Grid, Gizmos, Bounds (entity
  boxes), Helpers (the kind icons, names and legend, the selected entity's
  axes, the key hints) and Collision (every box, sphere and capsule collider
  as a wireframe; a trigger is yellow).
- **Gizmo:** axis colors from tokens; the hovered handle turns yellow
  (`#FFD33D`). Move has the three arrows and the two-axis plane squares;
  Scale has arrows on the entity's own axes, the same squares growing two
  axes together, and a box in the middle that scales all three. The handles
  are a fixed 90 px long on screen whatever the zoom. The toolbar's
  Pivot/Centre choice (P) sits them on the first selected entity's origin or
  at the middle of the selection; with Centre a turn and a group scale work
  round that middle.
- **In PIE:** 2 px `pie.border` around the viewport (amber `pie.paused`
  while paused, with a light tint over the picture) and a banner along the
  top: "Playing — edits are discarded on Stop" or "Paused — Step or
  Resume"; after Simulate it reads "Simulating — the camera is yours; edits
  are discarded on Stop" ("Simulating (paused) — Step or Resume" while
  paused). The editor's own overlays are off while playing --
  no grid, boxes, kind names or legend, gizmo, colliders or key hints -- and
  picking, gizmo dragging and asset drops are off; the picture is the
  game's. In a Play session the camera is the game's and Stop ejects back to
  the camera the play started from; in a Simulate session the game keeps its
  own camera, the view's is only borrowed for the picture, and Stop leaves it
  where the person moved it (`PieOverlay::simulating` says which). The shaded
  picture gets each frame's time while playing (one frame after Step while
  paused, nothing while editing), so physics, scripts and animation run. The
  stats row becomes the game's runtime overlay: CPU frame time, the script
  callbacks' time and the physics bodies and script instances join the
  counts. The game's runtime errors are listed under the banner -- up to
  three, the rest counted with "the Messages tool lists them all" -- and a
  row that came from an entity is a link: a click selects it. The same errors
  are posted once each to Messages with the entity target, so they outlive
  the session and a click there goes to the entity too.
- **The Game View tool:** the other half of Unreal's Scene/Game pair, an
  extension panel ("Game View", Scene category) beside the Live Viewport. It
  starts with a play session and stops with it, and draws the running game
  from its own camera -- the active Camera entity wherever the game's
  scripts, physics or animation have taken it, with its own field of view and
  projection -- with no editor chrome and no editor camera over it. The
  picture keeps its aspect, letterboxed in black, at a fixed session
  resolution (1280x720 by default) fitted to the window. Outside a session it
  is black with "The game is not running. Press Play (or Simulate) to see it
  from its own camera here."; a failed start says why once, and the next
  session tries again. Pause freezes it, Step advances exactly one frame
  (`GameViewPanel::LastState` reports playing/paused/simulating, whether the
  picture is there and its rectangle, for a host or a test).
- **Camera speed:** shows briefly in the middle ("Speed 4") when changed
  with the mouse wheel during fly mode.
- **Fly camera:** with the right mouse button held the view looks and
  W/A/S/D (Q/E down/up) moves; Shift runs; the wheel changes the speed
  instead of zooming. Focus (F) frames the selection by its models' boxes.
- **Camera bookmarks:** Ctrl+1..9 stores the current pose and 1..9 returns
  to it; a short message in the middle names the bookmark.
- **Projection:** the Scene View opens on the perspective orbit camera.
  The picture's Perspective chip (or Persp/Ortho above it) toggles a parallel
  projection without changing the angle, and Top, Front and Side above the
  picture jump to those axis views (orthographic); the orthographic
  zoom is kept apart from the perspective distance, so switching back restores
  the other.
- **Selection:** click picks (Ctrl toggles); a plain drag draws a marquee that
  replaces the selection, Ctrl+drag adds what it touches and Alt+drag removes
  it (Shift+drag still pans). Alt+click steps through whatever is stacked under
  the mouse, front to back. Ctrl+A selects every entity with a Transform and
  Ctrl+I inverts that selection. The marquee is blue for replace, green for
  add and red for subtract.

### 6.3 Hierarchy

- Columns: name (with icon), and eye/lock toggles on the right.
- Label the tree with the active scene name and entity count (the count is
  in the column's footer, see below). Search entity
  names in place with Ctrl+F (keeps matching parents visible and expanded,
  shows the match count, and preserves selection when it still matches;
  filtering out the selected entity clears Inspector selection rather than
  silently retargeting edits).
- Drag rows to reparent (a line indicator shows above, below, or "into").
  Alt-drag duplicates.
- Right-click: Create Empty Child, Rename, Duplicate, Delete, Create
  Prefab, Select Children, Focus, Copy/Paste.
- Prefab instances: `prefab`-colored name; an arrow on the right opens the
  prefab.
- Inactive (disabled) entities: `text.disabled`.

Implemented: the filter box (`ScenePanel::SetHierarchyFilter`) is a small search grammar, the same shape as the
Content Browser's: whitespace-separated terms all have to match; a bare term or `name:<text>` has to appear in the
entity's name; `type:<text>` has to appear in the name of one of its component types (so `type:model` finds everything
with a `ModelRenderer`). Matching and the directives themselves ignore case, and an empty directive (`type:`) adds no
term. A filtered hierarchy is still a tree rather than a flat result list: `VisibleEntities` adds every match's
ancestors, matches draw where they hang, the chain to a match is forced open, and branches with no match disappear; a
filter with no match says "No entities match." The box's hint spells the grammar out. Filtering is not an edit — no
command is recorded, and the selection stays where it is.

Implemented: the eye and the lock. Every row ends with an eye and a lock, drawn as shapes onto invisible buttons
(`RowToggle`) rather than as items that change the row: pressing inside that strip acts on the toggle, not on the
selection, drag or rename. The eye shows or hides the row's entity -- the whole selection when the entity is selected
-- through the engine's `Active` component (`SceneDocument::SetActive`, one `SetEntityActiveCommand` per entity inside
one transaction for a set). Hiding is saved with the scene, inherited by the entity's children, and honored by the
render scene, picking, the marquee and the update, because those already read `Active`/`IsActiveInHierarchy`; the
viewport also leaves it out of its selection outline and gizmo subjects. Undo puts
back exactly what was there, including "no Active component". A row whose entity or ancestor is hidden has its name in
`text.disabled`; the eye shows the entity's own flag, so a row hidden by a parent still shows an open eye and says in
its tooltip that a parent hides it. The lock is editor-only and not saved (`SceneDocument::SetLocked`, cleared with the
scene): the viewport neither picks, marquee-selects nor moves a locked entity, and the gizmo leaves it out of `Subjects`,
while the hierarchy still selects, renames, reparents and inspects it. Locking records no undo step. The row menu has
Hide/Show and Lock/Unlock for the same set.

Implemented: dragging several rows. A drag that starts on a selected row carries the whole selection
(`ScenePanel::DragSet`); one that starts on an unselected row carries just that row. Pressing a selected row of a
multi-selection keeps the selection until release, so the press can become a drag; a release without a drag selects
just that row, as a click always did. Dropping on a row, or on the entity count in the footer, reparents everything
carried as one undo step (`ScenePanel::ReparentEntities`; the count drops at the scene root). An entity whose ancestor
is carried too stays under that ancestor, so a subtree moves
intact; one that would go under its own descendant is skipped and counted in the status line while the rest land. The row
menu's "Move to the scene root" acts on the selection the same way. There is no above/below line indicator yet: a drop
always goes "into", because sibling order is by name.

Implemented: type badges and prefab state. Every row starts with a small coloured badge with a letter, saying what the
entity is (`ClassifyEntity`): Camera (C), Light (L), Model (M, also sprites, decals, terrain and tilemaps), Particles (F),
Audio (A), UI (U), Physics (P, bodies and colliders), Script (S, scripts and Blueprints), Volume (V), an entity with other
components (E) and an empty one with nothing but name, transform, parenting, tags and prefab bookkeeping (G). Kinds are
judged by component type names (`ComponentKind`), so a module's components get a badge without the hierarchy depending
on that module. When several apply, the earlier one in that list wins, so a camera with a model on it reads as a
camera. A prefab instance's root and parts have their name in the `prefab` blue, or in red when the instance's prefab
cannot be found. An entity with overrides of its own gets the Inspector's override bar at the row's left edge
(`PrefabRowStateOf`). Hovering the badge names all of it, for example "Model - part of a prefab instance (2
overrides)". The badge and the name are drawn over the row rather than as items of their own, so a row is still one item
for selection, drag and the context menu, and its height does not change. An icon font for the badges and the eye/lock
shapes is still open.

Implemented: the column's header from the concept -- "Hierarchy | Place" tabs at the left, + and ... at the right. The
tabs are drawn onto invisible buttons (`DrawHierarchyHeader`) rather than as ImGui tabs, which would take the whole
column and cannot report a separate rectangle per tab; the active one is in full `text` with an accent underline, the
other in `text.disabled`. `ScenePanel::LastHierarchyHeader` reports both tab rectangles and both buttons, and
`ActiveHierarchyTab`/`SetHierarchyTab` switch pages. **Place** is the catalog of actor kinds: a "Search actors" box and
one row per kind the Create menu offers (Empty Actor, Camera, Cine Camera), each with a one-line description. A click
adds the kind at the scene root through the same `CreateEntity` call the menu makes -- the same components, one undo step
-- selects the new entity and says so in the status line; the search hides rows whose label does not contain the text,
ignoring case. The **+** opens the same three items as a popup, and **...** offers Paste and Deselect All, so the actions
that need no page switch stay one click away. `ScenePanel_TheHierarchyHeaderSwitchesToThePlaceCatalog` checks the
rectangles' order, that a Place click lists the three kinds, that adding a Camera makes the same entity the menu makes,
that one undo removes it, and that the Hierarchy tab goes back and clears the catalog.

Implemented: the column's **footer**, pinned to the column's foot as the concept draws it. "+ Add entity" at the left
opens the same create popup the header's + opens, and the scene's entity count ("24 entities") sits at the right in the
muted colour. The count is a drag target too: an entity dropped on it goes back to the scene root (one undo step, like
the row menu's "Move to the scene root") and an asset from the Content Browser dropped on it is placed at the origin.
One line under the row says where a carried entity would land -- "Drop to parent: Rack" while a row is under the
pointer, "Drop to the scene root" otherwise -- and is empty when nothing is carried, so the footer's height never
jumps. The list (or the Place catalog) is a child above the footer, so a long scene scrolls under it rather than
pushing it off the column. `ScenePanel::LastHierarchyHeader` reports the footer's rectangles, the count's label and
the hint. `ScenePanel_TheHierarchyFooterAddsAndCountsTheWholeScene` checks the pinned position, the count following
the scene both ways, the one-row layout, and that + Add entity opens the create popup without adding anything.

### 6.4 Inspector

- Header: entity icon, editable name, enabled checkbox, tag dropdown,
  layer dropdown.
- One collapsible **card per component**, header shows icon + name +
  a ⋮ menu (Reset, Remove, Move Up/Down, Copy/Paste values, Open Script).
- Fields come from reflection (Phase 6), grouped by `Meta::category`.
- **Add Component** button at the bottom, full width, opens a searchable
  list grouped by category, with recently used at the top.
- **Lock** icon in the header keeps the Inspector showing the current
  entity while you select others.

Implemented: a selection of more than one entity is edited together. `InspectEntities` draws only the components every
selected entity has (`SharedComponents`), each through `InspectObjects`: the first entity's value is what the widgets
show, a field whose values differ reads "(multiple values)" (`ValuesEqual` compares strings by value and arrays element
by element, not by bytes), and an edit is copied to every entity and recorded as one `SetFieldOnEntitiesCommand` — a
whole drag merges to one step, and its label says "on N entities". Merely focusing or committing a mixed field does not
unify it. The Name box is shared the same way (the shared name, or "(multiple values)"), and typing renames the whole
selection in one transaction (`SceneDocument::RenameSelection`); "+ Add Component" adds to the entities that lack it and
"Remove Component" removes it from all, each one step. The identity line and prefab-override marks remain
single-selection.

Implemented: right-clicking a field's label opens the property menu — Copy Value, Paste Value and Reset to Default
(plus Revert to Prefab on an overridden field). The clipboard is one value of one type: Paste is offered only for a
field of that type and a paste into another type is refused rather than memcpy'd, and the clipboard owns its copy so
later edits at the source do not change it. Reset writes the field of a default-constructed component
(`DefaultFieldValue`), which the entity Inspector supplies as `InspectOptions::default_value`; asset documents that
pass no defaults simply do not get the item. Both actions write in place through the same report as a widget edit, so
they undo as one step — across the selection too — and a reset marks the prefab override. A paste or reset that would
change nothing is not recorded.

Implemented: the **card menu**. Each component header has a «...» button at its right edge, and right-clicking the
header opens the same menu: Copy Component, Paste Component Values, Reset Component, Revert Component to Prefab (only on
a prefab instance's component that has overrides) and Remove Component. Copy keeps the whole component in its own
clipboard, separate from the single-value one, and owns the copy; Paste is offered only on a component of that type.
Paste and Reset write every field the Inspector shows — read-only ones too, because a read-only field follows an
editable one, as a model's path follows its asset — and never a hidden field, which is runtime state. Each changed
field is one `SetFieldOnEntitiesCommand` carrying every entity's own old value, grouped in one transaction ("Paste X
values", "Reset X on N entities"), so undo restores each entity and prefab overrides are recorded as for any edit. On a
selection the menu acts on every selected entity; a selection where one entity lacks the component is refused whole, and
an action that would change nothing records nothing. `CopyComponent`/`PasteComponentValues`/`ResetComponent` are
callable without a mouse.

Implemented: the **instance override list**. On any entity of a prefab instance, the Inspector's prefab line is followed
by a collapsed "Overrides in this instance (N)". Opened, it lists every override of the instance across all its entities:
the entity's name, `Component.field_path`, and "prefab value -> instance value". The inspected entity's own rows are in
the override color. Each row has a Revert, and the list has Revert Whole Instance; each is one undo step that removes
the override(s) and re-resolves the instance (`InstanceOverrides`, `RevertInstanceOverride`, `RevertWholeInstance`).
An override the prefab no longer has a place for is listed as "no longer in the prefab" and reverts alone, by its
component's declared name, even when that type is not registered any more. Apply to Prefab and restoring removed
entities are not in the Inspector yet.

Implemented: the **header**, where the concept puts the entity's identity. The selection's name is the panel's title,
drawn a third larger and framed only while hovered; it is the rename field (`##inspector_title`), so clicking it edits
the name in place with the same merged undo step as before. Under it, muted, is what the entity is: its kind from the
components (`EntityKindName(ClassifyEntity)` — the word the hierarchy badge uses), "Blueprint instance" for an entity of
a prefab instance, and its first tag after a middle dot, as in "Blueprint instance · Gameplay". With several entities
the title is "N entities" over "Multiple selection", and the shared Name box stays below the search. The title and
subtitle rectangles are reported (`ScenePanel::LastInspectorHeader`) so a test checks the stack and the wording
(`ScenePanel_TheInspectorLeadsWithTheEntitysNameAndKind`).

Implemented: the header's **controls**, the rest of the concept's list. Under a single entity's identity sit an
"Enabled" checkbox, a tag dropdown and a layer dropdown. Enabled is the engine's `Active` component: unchecking hides
the entity and everything under it, and checks again in one undo step (`SceneDocument::SetActive`). The tag chip reads
the entity's first tag (or a muted "Tags") and opens the tags the scene uses, one checkbox per tag; toggling one adds or
removes that name on this entity — one undo step, and the `Tags` component itself is added when the entity had none. The
layer chip reads the current layer's name (or "Layer N" for an index the project has no name for) and opens the
project's layers (`ProjectSettings::layers`, supplied by the workspace through `ScenePanel::SetLayerNames`); choosing one
sets `Layer::index`, adding the component when the entity had none, again one undo step. `LastInspectorHeader` reports
the three rectangles, both chip labels and, while a popup is open, its rows and their rectangles, so a test clicks them
where a person would. `ScenePanel_TheHeaderTogglesEnabledTagsAndLayers` turns Enabled off and back, adds a tag to an
entity with and without a Tags component, and moves an entity to another layer, checking the component after each and
the undo. Not yet: the header's entity icon.

Implemented: the column's own **Inspector | World** tabs at its top, with ... at the right, as the concept draws them
(`DrawInspectorTabs`, reported by `ScenePanel::LastInspectorTabs`; drawn over invisible buttons rather than as an ImGui
TabBar, for the same reason as the hierarchy's). **World** is the scene's page rather than an entity's: no entity
header, and a "Sun", "Sky" and "Wind" section, each the first entity that has the `DirectionalLight`, `SkyLight` or
`Wind` component the renderer reads. The fields come from the same reflected widgets as the Inspector's cards
(`InspectObject` + `CommitFieldEdit` on that entity's GUID), so a World edit is saved with the scene and is one undo
step. A scene without one says so and offers "Add a Sun", "Add a Sky" or "Add Wind", which create the named entity at
the root with its component and select it (`ScenePanel::AddWorldPart`; `WorldPartEntity`/`WorldPartCount` read it back).
When the scene has several of a part, the page says "editing the first of N" and the first entity in the scene stays
the one edited. The Inspector's ... offers Clear selection and Clear property search.
`ScenePanel_TheInspectorSwitchesToTheScenesWorldPage` clicks both tabs at their rectangles, adds a sun (the entity and
its component, two undo steps), undoes it, adds the sky and the wind, and checks that a second sun leaves the first one
the edited one.

Implemented: a **Search properties** box at the top of the Inspector (`ScenePanel::SetPropertySearch`,
`property_search_`). It matches a top-level field when the field's name or its component's name contains the text
without regard to case (an empty box shows everything), so "range" finds `Weapon.range` and "Weapon" shows that
component's whole card. Components with no match are not drawn at all — their headers disappear too — and a search with
no results says "No properties match". Fields that would not be shown anyway (not EditAnywhere/ReadOnly) never match.
The box stays put while the selection changes, Add Component is hidden while a search is active, and filtering is not
an edit: no command is recorded. `FieldMatchesSearch`/`HasMatchingFields` hold the rule so other panels can use it.

### 6.5 Content Browser

Covered in [ROADMAP.md Phase 8](../ROADMAP.md). Additional rules:

Implemented: the listing opens as a grid of 96 px tiles (Grid/List in the toolbar, or `grid_view` on the panel), and
`editor/src/content/thumbnail_store.{h,cpp}` supplies the pictures. Textures and materials get one from `AssetThumbnail`;
every other kind, and a picture not made yet, draws the importer's colour with the name's first letter. A tile carries the
same git badge, drag payload, context menu and folder drop target as a row. Pictures are made on one worker thread -- its
own importer registry and derived data cache, and its own copy of the asset database, because importing registers
sub-assets -- and are kept in `Saved/Thumbnails/<guid>-<key>.png`. The key is the source file's size and modified time
plus the `.ameta`'s import settings and the dependencies' source hashes, not the `.ameta`'s timestamp: an import rewrites
the sidecar even when the result is a cache hit. A second open decodes those files instead of importing; the store counts
`Rendered()`, `LoadedFromDisk()` and `WithoutPicture()` so a test can tell. A changed source gets a new key, one render,
and its old file is removed.

Multi-select: click selects, Ctrl toggles, Shift extends from the anchor, and a rectangle dragged over the grid's tiles
selects what it touches (Ctrl+drag adds); Delete, Ctrl+D, Ctrl+A, F2 and Escape work while the listing has focus. Duplicate,
Delete and Move run on the whole selection as one batch -- then one rescan and one refresh, standing in for the grouped undo
step the asset database cannot provide. A delete is all-or-nothing and is refused, naming the users, while anything outside
the batch still refers to what it would remove. Duplicates are "<stem> copy", "copy 2", ..., with fresh GUIDs that import on
first use, and become the selection. Rename is inline on the tile or row (`RenameEntry`): a name with no extension keeps the
asset's and changing the extension is refused. The toolbar's Create menu creates one asset of any registered type with its
name focused, and the listing's context menu (right-click on the background) offers Select All, Create, Duplicate and Delete.

Narrowing: the search field takes words that must all match, `type:<importer>` (a substring of the importer's name) and
`path:<text>` (a substring of the content path); a search looks in subfolders, as it always did. A chip row under the
toolbar lists each importer in scope with its entry count -- click to keep only that type, click again to drop it, "All"
clears the chips; a selected chip stays listed at 0 when a search leaves nothing, so it can be switched off. "Subfolders"
widens the scope to the whole subtree; the count next to the toolbar reads "3 of 12 items" while anything narrows the
listing, and an empty narrowed listing says so and offers "Clear filters". Folder navigation is a breadcrumb line
("Content/Models/Crate") where every segment but the current one is a button. The list view's Name and Type headers sort;
the sorted one shows `^`/`v` and clicking it again flips the order, with folders always first. Ctrl+F focuses search.

Importing: the Import Settings drawer (toolbar, or an entry's menu) lists the asset's effective settings -- the importer's
defaults with its `.ameta`'s choices merged over them -- one widget per value, with Apply and Reimport, Reimport, Defaults
and Close. A value of the wrong kind or an unknown key is refused by name rather than written. Settings come from
`assets::ImportSettingsFor`/`SetImportSettings`; writing them makes the next scan reimport the asset. Reimport runs the
importer at once and says when the result came from the derived data cache. Files dropped from Explorer onto the window are
copied into the open folder (the scan writes each `.ameta`), selected, and reported in one notification; a name already there with
different contents refuses the batch instead of overwriting, and identical contents are just selected.

Opening: a double-click on an asset opens it in the editor that edits it. `EditorWorkspace::OpenAsset` handles every
kind the editor has a tool for (`.abp`, `.amat`, `.aanim`, `.ablend`, `.acue`, `.aui`, `.abt`, `.avfx`, `.asequence`,
`.ascene`/`.aesc`, `.atilemap`/`.atileset` and `.luau`), loading into the tool's open document and showing that tool;
`.amat` and `.abt` are assets the scan knows now (their importers are `Material` and `BehaviorTree`), so the listing can
show and open them. A tilemap loads with its tileset -- the map names it by GUID and the scan turns that into a path --
and `TilemapEditDocument` keeps both files, so `Save` writes them back where they came from and the tool's header shows
the map's file name. A `.atileset` opens a tilemap that uses it, since a tileset is edited through its map, and says
so when no map does. A kind an extension registered opens through its opener; when nothing edits the kind the open
is refused with a warning in Messages ("No editor") that says why, and `ContentBrowserPanel::LastOpenError` keeps the
same text. A document with unsaved changes is not replaced silently. The sample documents the tools start with are
marked saved (`MarkSaved()`), so they never block the first open.

The context menu's Copy Path records the asset's absolute path (`CopyPath`, `LastCopiedPath`) on ImGui's clipboard, and
Reveal in Explorer hands it to the host's revealer (`SetRevealer`; the workspace uses Explorer on Windows, `open -R`
on macOS and the parent folder elsewhere). The References submenu opens the viewer on Dependencies or Find usages
(referencers), switchable in the window, with every row a button that selects the asset and shows its folder
(`ShowReferences`/`ShowEntry`); the validation list's rows do the same, so a missing source or a broken reference is
one click from the asset.

- Thumbnail size slider (64–256 px); list view for large folders.
- Filter current-folder entries by supported asset type and name; search and
  type filters combine. Label the folder scope, show the visible/matching
  entry count when nothing is selected, focus search with Ctrl+F, and explain
  how to clear a no-match result.
- New assets are created with a name field focused for renaming right
  away.
- Assets with import errors show a red ⚠ corner badge; hovering shows the
  error.
- Unsaved assets show a `●` on the thumbnail.

### 6.6 Console / Output / Messages

- **Console:** engine log with severity filters, search, timestamps
  toggle, "Clear on Play" toggle, and a command input line at the bottom
  (CVars and commands, with auto-complete).
  Implemented: the severity row toggles Trace/Info/Warn/Error (trace off by
  default), a category picker lists the categories the output holds (copied
  log lines carry theirs; command output has none and shows under "All
  categories"), a text filter, and "Collapse", which folds consecutive
  identical lines into one row with an `(xN)` count. "Clear on Play" is on by
  default: the first frame of each play session starts the output empty.
  `ConsolePanel::VisibleLines()` returns exactly what the filters let through,
  with the collapse counts, for tests and hosts. No timestamps or source
  links yet.
- **Output:** build and compile output (C++ builds, shader compiles, cooks)
  with clickable file:line links.
- **Messages:** the editor's own warnings and errors that are not a log line, newest
  first, with severity, repetition count and age. Each can carry an entity, asset or
  file; clicking it selects the entity in the scene or opens the asset's folder in the
  Content Browser. *Clear* and *Mark all read* are in the header. This is the "fix
  these problems" list; Blueprint and asset checks post here as they gain them.

### 6.7 Status bar

The concept's row, left to right: a status dot with its label — green "Build succeeded"
after a cook or package, "Ready" before one, amber with the cook's stage ("Cooking 42%")
or "Game running" while work is under way, amber "Build failed" after one — then the
platform ("Windows · Vulkan"; the OS is the build's, the backend's name is the host's and
the segment is left out when no host names one), the open project (tooltip: its full
path), the active document's name with `*` while it has unsaved changes, the
source-control branch with "· synced" or "· unsaved changes" (left out outside a
repository; a detached HEAD shows the commit id), the scene's entity count, how many
entities are selected (left out at zero), the play state ("Editing", or
"Playing"/"Paused" in amber; a Simulate session reads "Simulating"/"Simulating
(paused)"), the CPU frame time ("CPU 3.1 ms"), and the unread message
count as a button — clicking "Messages (2)" opens the Messages tool and marks them read.
A green dot with "Local session ready" sits at the right end. The branch and its sync
state are read from the project's repository when it opens and by the shell every few
seconds, not every frame, because they ask git.

### 6.8 Project Hub

The start screen when the editor is launched with no project, and File >
Project Hub at any time. The open project's path sits at the top, then a path
field with Browse beside it where the platform has a picker ("pick or type" is
one row, not two ways to do the same thing). The recent list is newest first:
clicking a row opens it, a row whose file is gone is marked Missing and
cannot be opened, its Remove button drops just that row, and "Remove missing
projects" drops all of them and saves. The New Project template list is
embedded below it rather than in a second window. Opening or creating a project
closes the hub; a failed open leaves it open, says why in its status line, and
posts the same error to Messages.

### 6.9 Help

*Help > Keyboard Shortcuts* (F1) opens a sheet of every chord the editor has,
grouped by menu (File, Edit, then the rest, then "Other" for toolbar and
palette actions that have no menu) and with a Where column — Anywhere, Scene
tool or Scene hierarchy — because a Scene chord does nothing until that tool has
focus. The rows are generated from the command table (`CommandRegistry::Shortcuts`),
not written by hand, so a chord that is removed disappears from the
sheet and a new one appears without a second edit; a footer points at the
command palette for actions that have no chord.

*Help > About Aether Editor* shows the engine version, whether this is a release
or an assertions-on build, the tool count and the open project, with a button to
the shortcut sheet.

### 6.10 Menus

The bar is File, Edit, Asset, Actor, Tools, View, Window and Help. Every item comes from
the command table (except the shell's own Window > Layout entries and the Tools menu's tool
list), so a label, a chord and the action are written once.

- **File**: New, Open, Save, Save As, Open Project, Project Hub, Quit.
- **Edit**: Undo, Redo, Duplicate, Delete, Copy, Paste, Rename.
- **Asset**: Content Browser (focuses it), Refresh Assets, Validate Assets. The
  browser is where assets are created, moved and committed, so the menu opens it
  rather than repeating those actions.
- **Actor**: Create Empty Actor, Create Camera, Create Cine Camera — the same
  kinds as the hierarchy's Create menu, selected and undoable.
- **Tools**: every tool by category, checked while its window is open.
- **View**: Command Palette, Preferences.
- **Window**: Layout (Default, Level design, Scripting, Animation, then the
  saved layouts, Save Layout As..., Reset to Default; §4.2).
- **Help**: Keyboard Shortcuts (F1), About.

---

## 7. Interaction rules

### 7.1 Selection

- Click selects; Ctrl+click toggles; Shift+click selects a range (in
  lists); drag a box in the viewport to box-select (Ctrl adds, Alt
  removes).
- Selection is **shared** between Viewport, Hierarchy and Inspector, and is
  part of undo history (undoing a delete restores the selection too).
- Esc clears selection (outside PIE).

### 7.2 Drag and drop

| Drag from | Drop onto | Result |
|---|---|---|
| Content Browser asset | Viewport | spawn at the surface under the cursor (ghost preview first) |
| Content Browser asset | Asset field | assign |
| Content Browser asset | Hierarchy row | spawn as child of that entity |
| Content Browser asset | Blueprint graph | a node that references it (Spawn Prefab, Play Sound, and so on) |
| Hierarchy entity | Content Browser | create a prefab from it |
| Hierarchy entity | Hierarchy entity | reparent |
| Hierarchy entity | Entity field / Blueprint graph | reference / Get node |
| OS file explorer | Content Browser | import |

The drop target always shows a preview (outline plus a label saying what
will happen) before release. Invalid targets show a "no" cursor.

### 7.3 Focus and keyboard

- The panel under the mouse gets scroll input; the **focused** panel
  (last clicked, shown with a 1 px `accent` top edge) gets keyboard input.
- Shortcuts are context-sensitive: W/E/R go to the viewport only when the
  viewport or Hierarchy is focused, never while typing in a text field.
- Every menu item, the command palette and the keyboard read one table,
  `editor/src/workspace/command_registry.{h,cpp}`, so a label, a chord and
  the action behind it exist once. A chord declares a scope (`Global`,
  `Scene`, `SceneTree`); the workspace polls `Global` and the Scene panel
  polls its two, which is what keeps Ctrl+S in a focused graph editor from
  meaning "save the scene" as well. Modifiers match exactly, and a startup
  test fails on a duplicate id or on two chords that overlap. The same table
  generates the F1 shortcut sheet (§6.9).
- Tab/Shift+Tab move between fields in the Inspector; Enter commits;
  Esc reverts a field being edited.

### 7.4 Editing and saving

- Scenes and assets save explicitly (Ctrl+S). The open scene is also **autosaved** while it has
  unsaved changes, every 5 minutes by default (*View > Preferences*: on or off, 30 s to 1 h), into a
  per-project recovery slot under the user's config folder (`%APPDATA%/Aether/Autosave`). An
  autosave never writes the scene file, and saving the scene or undoing back to the saved state
  removes it.
- Closing the editor (File > Quit, or the title-bar X) with an unsaved scene asks: *Save and quit*,
  *Quit without saving*, *Cancel*. A normal quit removes the recovery slot; only a session that ends
  without one leaves it behind.
- If the editor ends without a normal quit (a crash, a kill), the next launch on the same project
  offers to recover the autosave: *Recover the autosave* (the scene comes back dirty, under its own
  name, and the file on disk is untouched until it is saved), *Discard it*, or *Not now*.
- Closing lists every unsaved document that already has a file (the scene is listed even when it is
  still untitled) with a checkbox, checked by default. *Save and quit* writes the checked ones and
  leaves the others on disk as they are. A document that has never been saved to a file, other than
  the scene, is not in the list: there is nowhere to write it until Save As.
- The quit prompt asks the active document through the `EditorDocument` contract (kind, name,
  `IsDirty()`), not the Scene panel directly. A panel may front `Save()` with its own naming
  defaults and overwrite check -- the Scene toolbar does -- but the document is what changes.
- Opening and saving a scene can go through the system's own file picker: *File > Open Scene* and
  *File > Save Scene As* use it, and the Scene toolbar has a "..." button for Open. A picked file
  under the content folder is shown there by its scene name; one from elsewhere keeps its absolute
  path. The picker is `core/file_dialog.{h,cpp}` (`IFileDialog` on Windows, zenity or kdialog on
  Linux); where the platform has none, the toolbar's typed path is still the way, so the commands
  fall back to it instead of doing nothing. The toolbar's own *Save As* stays typed, for renaming
  without a dialog.
- The Scene toolbar also keeps a *Recent* list: the last ten scenes opened, saved or recovered, newest
  first, stored per project in `Saved/recent_scenes.json`. Opening or saving a scene that is already
  listed moves it to the front rather than adding a duplicate, and a path written absolutely is shown
  by its scene name when it is under the content folder. A listed file that no longer exists is marked
  "(missing)", with a *Remove missing scenes* item to prune the list; choosing an entry goes through
  the same unsaved-changes prompt as the content-folder list. The typed path and the picker therefore
  remain one way in, not the only one.

---

## 8. Feedback: states, notifications, progress and errors

### 8.1 Toasts

- Bottom-right, stacked, up to 4 visible. Info and success disappear after
  4 s; warnings after 8 s; errors stay until dismissed. Each has an X.
  Clicking a toast opens Messages, where the links are.
- Built: `core/notifications.{h,cpp}` keeps the history and expiry, and
  `ui/notification_overlay.{h,cpp}` draws the toasts and the Messages list. The
  editor posts save, autosave and recovery results and failures. A warning that
  repeats back to back is one row with a count.
- A toast can carry one action ("Show in Messages", "Undo").
- Examples: "Saved Level_01" (success), "BP_Door compiled with
  1 warning" (warning, action: Show), "Import failed: T_Rock.png is not a
  valid PNG" (error).

### 8.2 Empty states

Every panel that can be empty explains what to do:

| Panel | Empty state text | Button |
|---|---|---|
| Hierarchy | "This scene is empty. Drag assets from the Content Browser, or create an entity." | + Create |
| Inspector | "Select something in the viewport or Hierarchy to see its properties." | — |
| Content Browser with no project | "Create a project or open one to browse assets, place models, and edit scenes." | Open Project… · Create Project… |
| Content Browser folder | "This folder is empty. Drag files here to import them." | Import… |
| Blueprint event graph | "Right-click or press Tab to add your first node. Try Event BeginPlay." | Add BeginPlay |
| Console | "No messages yet." | — |

### 8.3 Progress

- Short tasks (under 1 s): no indicator.
- Background tasks: status-bar progress with the task name, clickable for a
  task list with Cancel buttons.
- Blocking tasks (should be rare, for example a first-time shader cache
  build): modal with progress, an estimate, and Cancel where possible.

### 8.4 Errors

- Errors appear **where the problem is**: a red node header in a
  Blueprint, a red badge on an asset thumbnail, a red underline in the
  code editor. They also appear in Messages, linked back.
- Error text says what happened, why, and what to do: "Can't compile
  BP_Door: the Branch node's Condition pin needs a bool, but it's connected
  to a float. Connect a comparison node, or use a Float to Bool
  conversion."

---

## 9. Accessibility requirements (editor)

- Every control is reachable and operable by keyboard.
- UI scale 75–200%; all layouts must still work at 200% on 1920×1080.
- Colors are never the only signal: Blueprint pin types also have shapes
  (circle = value, triangle = exec, grid = array, diamond = set, a
  two-color circle = map), and errors also have an icon.
- Colorblind-safe palette check for axis colors and pin colors (the test
  simulates protanopia/deuteranopia/tritanopia and checks distinguishability).
- Screen reader names for toolbar buttons and dialogs (Phase 35).

---

## 10. Plan for splitting `editor/main.cpp`

Today's editor is one ~2,000-line file. This maps its current contents to
the new layout from [ROADMAP.md Phase 7](../ROADMAP.md). Move one area per
PR, and run the headless screenshot check
(`AETHER_EDITOR_MAX_FRAMES` + `AETHER_EDITOR_SCREENSHOT`) before and after
each move to confirm nothing changed.

| Current code in `editor/main.cpp` | Moves to |
|---|---|
| `ApplyFriendlyEditorStyle()` | `editor/src/ui/Theme.{h,cpp}` (as `Theme::Apply`) |
| `ModelRenderer`, `SetModelPath`, `Parent`, `ComputeWorldTransform`, `WorldPosition`, `WouldCreateCycle` | runtime components: `engine/include/aether/scene/{components,hierarchy}.h` (they're game-relevant, not editor-only) |
| `ForEachWithEntity` | `engine/include/aether/ecs/world.h` (a general ECS helper) |
| `EditorCamera` | `editor/src/tools/EditorCamera.{h,cpp}` |
| `InvertMatrix4x4`, `InverseGeneral` | `engine/include/aether/math/mat4.h` (general math) |
| `Ray`, `ScreenPointToRay`, `RaySphereIntersect`, `ScreenPos`, `WorldToScreen`, `PointSegmentDistance2D`, `ClosestPointOnAxisToRay` | `engine/include/aether/math/geometry.h` (math) plus `editor/src/tools/Picking.cpp` |
| Instanced quad shader, `CreateRootSignature`, `CreatePSO` | `editor/src/render/DebugShapesRenderer.cpp` (until Phase 14 replaces it) |
| glTF shader, `GltfFrameConstants`, `CreateGltfRootSignature`, `GltfRenderData` | `editor/src/render/ModelRenderer.cpp` (until Phase 14) |
| Gizmo shader, `GizmoVertex`, `CreateGizmoRootSignature` | `editor/src/tools/Gizmo.cpp` |
| `ListAvailableGltfModels` | `editor/src/panels/ContentBrowserPanel.cpp` (until Phase 8's AssetDatabase) |
| `SpawnSphere` | `editor/src/core/EditorActions.cpp` (becomes an undoable command in Phase 7) |
| `SaveBackbufferScreenshot` | `editor/src/app/Screenshot.cpp` (shared with the demos later) |
| Main menu bar (View, Help menus) | `editor/src/app/MainMenu.cpp` |
| "Aether Editor" window (spawn, play/pause, save/load) | `editor/src/panels/ToolbarPanel.cpp` + `editor/src/core/PlayMode.cpp` |
| "Confirm Delete" popup | `editor/src/ui/Dialogs.cpp` (`ui::ConfirmDialog`) |
| "Asset Browser" window | `editor/src/panels/ContentBrowserPanel.cpp` |
| "Hierarchy" window | `editor/src/panels/HierarchyPanel.cpp` |
| "Inspector" window | `editor/src/panels/InspectorPanel.cpp` (made generic in Phase 6) |
| "Help" window | `editor/src/panels/HelpPanel.cpp` |
| `main()` frame loop, device/swap chain setup | `editor/src/app/EditorApp.cpp` + a tiny `editor/main.cpp` |

Suggested PR order: math and geometry helpers → runtime components →
Theme → each panel → render helpers → `EditorApp`. After the last step,
`editor/main.cpp` is about 20 lines.
