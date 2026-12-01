#pragma once

#include "aether/core/base.h"
#include "aether/ecs/entity.h"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Every tool editor the engine has, in one place: the Blueprint, Material,
// animation, AI, audio, VFX, UI, world, networking, debug and project
// (Project Settings, Build and Package) tools, each on
// a sample document so it opens on something real. The Windows editor
// (D3D12) and the portable editor shell (Vulkan) both host it, so neither
// shows less than the other.
//
// Drawing: DrawToolsMenu() goes inside the host's BeginMainMenuBar(),
// DrawHub() is one window with every tool (a list by category and the
// selected tool), and DrawWindows() draws the tools popped out into their
// own windows. All of it is plain Dear ImGui, so it runs headless too.

namespace aether {
class World;
namespace gas {
class AttributeSystem;
class EffectSystem;
class AbilitySystem;
class EffectLibrary;
class AbilityLibrary;
} // namespace gas
} // namespace aether

namespace aether::assets {
class AssetDatabase;
}

namespace aether::editor {

class BuildPackageWindow;
class ExtensionRegistry;
class ScenePanel;
class EditorScripts;
class CommandRegistry;
class EditorDocument;
class NotificationService;
class FileDialog;
class SceneViewPanel;
class CodeDocument;
class TilemapEditDocument;
struct EditorSettings;

class EditorWorkspace {
public:
    // `project_file`: the .aproject the Project tools (Project Settings,
    // Build and Package) work on; empty for a sample project (SampleProject()).
    explicit EditorWorkspace(std::filesystem::path project_file = {});
    ~EditorWorkspace();
    EditorWorkspace(const EditorWorkspace&) = delete;
    EditorWorkspace& operator=(const EditorWorkspace&) = delete;

    // Per frame, before drawing: runs the networked play session and the
    // console's queued log lines.
    void Update(f32 dt);

    // A small project with a startup scene, made under the temp folder the
    // first time and reused after; empty if it can't be made.
    static std::filesystem::path SampleProject(std::string* error = nullptr);
    const std::filesystem::path& ProjectFile() const;
    // Points the Project tools (settings, Build and Package, Plugins) and
    // the plugins' modules at another project. False if it isn't one.
    bool OpenProject(const std::filesystem::path& project_file);

    // Stage 1 of docs/design/EDITOR_PARITY_AUDIT.md: the project hub. A host shows it at launch when it was given no
    // project; it lists the projects opened recently, creates one from a template, and opens one from disk. Drawn by
    // DrawWindows, so both shells and a headless test see the same thing.
    bool project_hub_open = false;
    void OpenProjectHub();
    // The recent list the hub shows, most recent first, as last saved (entries may name files that are gone).
    const std::vector<std::filesystem::path>& RecentProjectFiles() const;
    // Where that list is read from and written to. Defaults to the per-user config folder; a test points it at a
    // scratch file. Loading happens here, so a file written by an earlier session is visible at once.
    void SetRecentProjectsFile(const std::filesystem::path& file);
    // Drops the entries whose project file no longer exists, and saves. Returns how many went.
    std::size_t RemoveMissingProjects();
    // The native picker the Open Project actions use, filtered to .aproject. No value when the platform has no
    // picker (the hub then has a path field); an empty path when the user cancelled.
    std::optional<std::filesystem::path> PickProjectFile();
    // The picker itself, so a test can answer for the platform. Not owned; it also becomes the Scene panel's.
    void SetFileDialog(FileDialog* dialog);

    // What plugins, game modules and the project's editor scripts add (§26.5):
    // panels (tools under "Extensions"), menus, property drawers, asset types.
    ExtensionRegistry& Extensions();
    // The project's Luau editor scripts (Content/Editor/*.luau).
    EditorScripts& Scripts();

    // The world the Gameplay Debugger shows (the host points it at the world being played and
    // clears it with nullptr, which goes back to the built-in sample), and the running gameplay
    // systems its actions go through (any may be null).
    void SetGameplayWorld(World* world, gas::AttributeSystem* attributes = nullptr, gas::EffectSystem* effects = nullptr, gas::AbilitySystem* abilities = nullptr);

    struct GameplaySource {
        World* world = nullptr;
        gas::AttributeSystem* attributes = nullptr;
        gas::EffectSystem* effects = nullptr;
        gas::AbilitySystem* abilities = nullptr;
        const gas::EffectLibrary* effect_library = nullptr;
        const gas::AbilityLibrary* ability_library = nullptr;
        Entity selected = kNullEntity; // a handle in world, never the authoring scene's handle
        u64 world_generation = 0; // providers may distinguish different lifetimes at the same address
    };
    // Queried immediately before each debug draw. A missing world shows the sample instead.
    void SetGameplaySourceProvider(std::function<GameplaySource()> provider);

    usize ToolCount() const;
    const char* ToolName(usize tool) const;
    const char* ToolCategory(usize tool) const;
    // One sentence on what the tool is for, shown under its name in the list and at the top of the open tool: the hub
    // should not be a list of bare names.
    const char* ToolDescription(usize tool) const;
    // The tool whose name starts with `name` (case-insensitive), or -1.
    i64 FindTool(std::string_view name) const;

    // The tool the hub shows.
    usize Selected() const;
    void Select(usize tool);
    // Popped out into its own window.
    bool IsWindowOpen(usize tool) const;
    void SetWindowOpen(usize tool, bool open);

    // The tool's contents, into the current window.
    void DrawTool(usize tool);
    // The open scene (the Scene tool's document and actions), for a host's own menus and shortcuts.
    ScenePanel& Scene();
    // The current project's guarded Build and Package tool; null without a project.
    BuildPackageWindow* PackageWindow();
    // The Tilemap tool's document, for a host's file actions and for tests.
    TilemapEditDocument& Tilemap();
    // The Luau editor's text. A sample until a script is opened, so it has no file to save.
    CodeDocument& Script();
    // The Scene View's camera, tools and view mode, for a host that gives it a rendered picture (the shell's Vulkan shading).
    SceneViewPanel& SceneView();
    // The document the shell's quit prompt asks about (Stage 0 of docs/design/EDITOR_PARITY_AUDIT.md): name, dirty
    // state, undo history and save, without the caller knowing it is a scene. Stage 1's tabs make it the focused
    // tab's document; the scene is the first document and stays open as long as it is the last one.
    EditorDocument& ActiveDocument();
    const EditorDocument& ActiveDocument() const;

    // The open documents as tabs (Stage 1 of docs/design/EDITOR_PARITY_AUDIT.md). The scene opens its own document;
    // an asset editor opens its document with OpenDocument when it is shown, and opening it again focuses the tab it
    // already has. Closing a dirty document is refused unless `discard` is true, and the last tab always stays open.
    // DrawDocumentTabs draws the strip into the current window, with a close prompt for unsaved changes.
    std::size_t DocumentCount() const;
    std::size_t ActiveDocumentIndex() const;
    EditorDocument& DocumentAt(std::size_t index);
    const EditorDocument& DocumentAt(std::size_t index) const;
    std::size_t OpenDocument(EditorDocument& document);
    void ActivateDocument(std::size_t index);
    bool CloseDocument(std::size_t index, bool discard = false);
    bool CloseOtherDocuments(std::size_t index, bool discard = false);
    void DrawDocumentTabs();
    // Closing through the tab strip: a clean document closes at once; a dirty one sets up the prompt. Its answers are
    // public so a headless host can make them too. SaveAndCloseDocument is false (and the prompt stays) when the save
    // itself fails.
    void RequestCloseDocument(std::size_t index);
    bool ClosePromptOpen() const;
    bool SaveAndCloseDocument();
    void CloseDocumentWithoutSaving();
    void CancelCloseDocument();
    // What the editor wants to tell the user (Stage 0 of docs/design/EDITOR_PARITY_AUDIT.md): the toasts DrawWindows
    // shows and the rows the Messages tool lists. Save, autosave and recovery failures are posted here; a host with a
    // status bar may also read UnreadCount().
    NotificationService& Notifications();
    const NotificationService& Notifications() const;
    // The commands the editor has (Stage 0 of docs/design/EDITOR_PARITY_AUDIT.md): each with a stable id, a label,
    // a default chord, the context its chord applies in, an enabled predicate and an action. The menus, the palette
    // and the keyboard read this one table; a host may add its own (View's "Reset layout" is the shell's).
    CommandRegistry& Commands();
    const CommandRegistry& Commands() const;
    bool RunCommand(std::string_view id);
    // Draws the registry's items for one menu ("File", "Edit", "View") into the current ImGui menu, with their
    // chords and enabled state. Each switches the hub to the tool it belongs to where that makes the result visible.
    void DrawMenuItems(const char* menu);
    // An "Edit" menu (Undo, Redo, Duplicate, ...): the host puts it inside its menu bar.
    void DrawEditMenu();
    // A "Tools" menu: each category's tools; picking one pops it out.
    void DrawToolsMenu();
    // A window with every tool. `open` (optional) gets the title-bar X.
    void DrawHub(const char* title = "Tools", bool* open = nullptr);
    // The hub in two pieces for a host that docks them separately (the shell puts the list on the left and the open
    // tool in the middle): the search and the list by category; and the selected tool with its name, category and
    // description. DrawHubContents is both side by side.
    void DrawToolList(f32 width = 0.0f);
    void DrawSelectedTool();
    // The workspaces across the top, where the editor concept puts them (World, Script, Blueprint, Animation, AI,
    // Audio, UI, Material, Sequence, Network, Profiler): each tab opens the tool it is named for, with its icon and
    // the active one lit. DrawWorkspaceStrip fills the current window, which a host makes a short strip of its own;
    // WorkspaceTabs is what the last draw laid out -- each tab's label, the tool it opens, its rectangle in screen
    // coordinates and whether it is the active one -- so a host can align its own chrome and a test can click a tab.
    struct WorkspaceTab {
        std::string label;
        std::string tool;
        f32 min_x = 0.0f, min_y = 0.0f, max_x = 0.0f, max_y = 0.0f;
        bool active = false;
    };
    // The strip's right end, where the concept puts Play: a green chip while editing, then Pause (or Resume), Step and
    // Stop beside it, and the backend's name after a divider. All three are the open document's own calls, so the chip
    // cannot disagree with the toolbar, the menu or the status bar. WorkspaceStripPlays is what the last draw laid out
    // (screen rectangles), so a test can click them as a person does.
    struct StripPlay {
        bool visible = false;
        f32 main_min_x = 0.0f, main_min_y = 0.0f, main_max_x = 0.0f, main_max_y = 0.0f; // Play / Pause / Resume
        f32 simulate_min_x = 0.0f, simulate_min_y = 0.0f, simulate_max_x = 0.0f, simulate_max_y = 0.0f; // Simulate, while editing
        f32 step_min_x = 0.0f, step_min_y = 0.0f, step_max_x = 0.0f, step_max_y = 0.0f;
        f32 stop_min_x = 0.0f, stop_min_y = 0.0f, stop_max_x = 0.0f, stop_max_y = 0.0f;
    };
    void DrawWorkspaceStrip(const char* backend = nullptr);
    const std::vector<WorkspaceTab>& WorkspaceTabs() const;
    const StripPlay& WorkspaceStripPlays() const;
    // The trail the toolbar's right end shows: "Game / <project> / <document>", the concept's "Game / Ironvale /
    // Main World". The project slot says "Untitled Project" and the document one the active document's name.
    std::string Breadcrumb() const;
    // The concept's menu bar names the project beside the mark -- "Ironvale" with a dot and "All changes saved" (or
    // "Unsaved changes") in the active document's words -- and puts the user's initials in a circle at the right end
    // past the search box. Both are drawn into the host's menu bar, and their rectangles are reported so a host can
    // align its own chrome and a test can find them.
    struct MenuChip {
        bool visible = false;
        f32 min_x = 0.0f, min_y = 0.0f, max_x = 0.0f, max_y = 0.0f;
    };
    std::string ProjectChipLabel() const;
    const MenuChip& LastProjectChip() const;
    const MenuChip& LastAvatar() const;
    void DrawProjectChip();
    void DrawUserAvatar();
    // The avatar's letters: the first letters of the OS user name unless a host (or a test) sets them.
    std::string UserInitials() const;
    void SetUserInitials(std::string initials);
    // Opens the tool a workspace tab stands for; false (and nothing changes) when no workspace has that label.
    bool SelectWorkspace(std::string_view label);
    // The label of the workspace the open tool belongs to; empty for a tool that no tab opens.
    std::string ActiveWorkspace() const;
    // The hub's contents into the current window (the shell fills its main area with this).
    void DrawHubContents();
    // The popped-out tool windows.
    void DrawWindows();
    // The main toolbar (Stage 1 of docs/design/EDITOR_PARITY_AUDIT.md), into the current window: Save, Undo and Redo
    // from the command table, the Scene View's transform mode, space and snap, Build and Package and Settings, and the
    // concept's breadcrumb with its save dot at the right end. Play lives on the strip above, where the concept puts it.
    // A host draws it along the top; the toolbar adds no state of its own, so a headless test can draw it too.
    void DrawMainToolbar();

    // The bottom status bar (Stage 1 of docs/design/EDITOR_PARITY_AUDIT.md), into the current window, in the concept's
    // order: a status dot with "Build succeeded"/"Ready"/the cook's stage, the platform ("Windows · Vulkan"), the open
    // project, the active document with a dirty mark, the branch and whether its working tree is clean, the scene's
    // entity count, the selection, the play state, the CPU frame time, and the unread message count as a button that
    // opens Messages -- with a green-dot "Local session ready" at the right end. A host draws it along the bottom.
    // StatusBar() is what the bar would show, so a test can read it.
    struct StatusBarInfo {
        std::string status;   // the leading dot's label: "Ready", "Build succeeded", "Build failed", "Cooking 42%", "Game running"
        bool status_ok = true; // the dot is green (idle, nothing failed); amber while a build or the game runs, or after a failure
        std::string platform; // "Windows · Vulkan"; empty when the host set no backend
        std::string project;  // the project's file stem; "No project" when there is none
        std::string document; // the active document's display name
        bool dirty = false;
        const char* play = "Editing"; // "Editing", "Playing" or "Paused"
        std::string job;              // an active cook/package or a launched game; empty when idle
        std::size_t selected = 0;     // entities selected in the scene
        std::size_t entities = 0;     // entities in the active scene
        std::string branch;           // the source-control branch; empty outside a repository
        bool synced = true;           // the branch's working tree has no uncommitted changes
        std::size_t unread = 0;
    };
    StatusBarInfo StatusBar();
    // The bar's own rectangles last frame, in screen coordinates, so a host can align its chrome to the right end and a
    // test can check "Local session ready" sits at the right edge.
    struct StatusBarRects {
        bool local_visible = false;
        f32 local_min_x = 0.0f, local_min_y = 0.0f, local_max_x = 0.0f, local_max_y = 0.0f;
    };
    const StatusBarRects& LastStatusBarRects() const;
    void DrawStatusBar();
    // The platform segment's backend ("Vulkan"), which the host knows; the OS comes from the build. Empty leaves the
    // segment out.
    void SetBackendLabel(std::string label);
    // Whether the branch's working tree is clean ("main · synced" against "main · unsaved changes"): from git when it
    // is refreshed, or set by a host using another VCS and by tests.
    void SetSourceControlSynced(bool synced);
    // Reads the branch from the open project's repository and caches it for the status bar (a detached HEAD shows
    // the commit id). Run when a project opens and periodically by the host -- not per frame, since it asks git.
    void RefreshSourceControl();
    // Sets the branch the status bar shows instead of asking git (a host using another VCS, and tests).
    void SetSourceControlBranch(std::string branch);

    // Data safety (Stage 0 of docs/design/EDITOR_PARITY_AUDIT.md): the editor writes the open scene into a
    // per-project recovery slot while it has unsaved changes, and offers it back when the last session did not end
    // cleanly. A clean save or a normal quit removes the slot; only an interrupted session leaves one to recover.
    EditorSettings& Settings();
    bool SaveSettings();
    // The open scene has edits that were never written to its file.
    bool HasUnsavedChanges() const;
    // A recovery autosave is waiting for this project.
    bool HasRecoverableAutosave() const;
    // Writes the open scene into its recovery slot now. False when it can't be written (Play mode, no project, no
    // unsaved changes); the reason goes to the log.
    bool AutosaveNow();
    // Makes the recovery autosave the open scene, keeping the scene file on disk untouched and the document dirty
    // until it is saved. False when there is nothing to recover, it can't be read, or the open scene has unsaved
    // changes of its own (the Scene panel says so).
    bool RecoverAutosave();
    // Throws the recovery autosave away.
    void DiscardAutosave();
    // Shows the recovery prompt when a slot exists; a host calls it once, after construction. DrawWindows draws the
    // prompt, so it works in both shells.
    void OfferRecovery();

    // Quitting. File > Quit and the title-bar X go through RequestQuit(); with unsaved changes it shows the prompt
    // DrawWindows draws, and on_quit_confirmed runs once the user has saved (or chosen to quit anyway). With nothing
    // unsaved it runs at once, before RequestQuit returns. The prompt lists every unsaved document that has a file
    // (and the scene, which can still be untitled) with a checkbox; SaveAndQuit writes the checked ones and leaves
    // the rest. The prompt's answers are public so a headless host can make them too; SaveAndQuit is false (and the
    // prompt stays) when a checked save fails.
    void RequestQuit();
    bool QuitPromptOpen() const;
    struct QuitUnsavedItem {
        std::string kind;
        std::string label;
        bool save = true;
    };
    std::size_t QuitUnsavedCount() const;
    QuitUnsavedItem QuitUnsavedAt(std::size_t index) const;
    void SetQuitUnsaved(std::size_t index, bool save);
    bool SaveAndQuit();
    void QuitWithoutSaving();
    void CancelQuit();
    std::function<void()> on_quit_confirmed;

    // View > Preferences: autosave, on or off and how often. Plain UI state, like the palette's.
    bool preferences_open = false;

    // Help (Stage 1 of docs/design/EDITOR_PARITY_AUDIT.md): the shortcut cheat sheet, generated from the command table
    // so it cannot list a chord the editor no longer has, and About. Plain UI state, like the palette's.
    bool shortcuts_open = false;
    bool about_open = false;
    // A "Help" menu: Keyboard Shortcuts (F1) and About Aether Editor, both from the table. The host puts it in its bar.
    void DrawHelpMenu();

    // Phase 43.5: the command palette. Plain UI state, like a tool's window flag, so a host --
    // or a headless test -- can open it without a keybinding. DrawWindows() draws it.
    bool command_palette_open = false;
    void DrawCommandPalette();
    // Opens the palette with the keyboard in its search field (Ctrl+K and Ctrl+Shift+P both land here). That field and
    // the menu bar's search box edit the same text, so the first character typed is a search either way.
    void OpenCommandPalette();
    // The palette's query as the menu bar's box holds it; empty while the palette is closed.
    const std::string& PaletteQuery() const;
    // The menu bar's search box, where the concept draws "Search commands, assets... Ctrl K": typing (or clicking)
    // opens the palette with that query. A host draws it at the right end of its menu bar; the box's rectangle is
    // reported so a test clicks it as a person does.
    struct CommandSearchBox {
        bool visible = false;
        f32 min_x = 0.0f, min_y = 0.0f, max_x = 0.0f, max_y = 0.0f;
    };
    void DrawCommandSearch(f32 width = 280.0f);
    const CommandSearchBox& LastCommandSearch() const;
    // What the palette searches and what it does with a chosen asset. The host supplies both:
    // the workspace does not own the asset database, and "opening" an asset is a host decision.
    // With no database the palette lists tools only; with no opener, choosing an asset does
    // nothing rather than pretending to succeed.
    void SetAssetDatabase(const assets::AssetDatabase* database);
    void SetAssetOpener(std::function<void(const std::string&)> opener);

    // Stage 3: files dragged from the OS window (Explorer) onto the editor. The host calls this from the window's drop
    // hook; the files land in the Content Browser's open folder unless one is refused, and the result is a notification.
    // Focuses the browser on success.
    bool ImportDroppedFiles(const std::vector<std::string>& files, std::string* error = nullptr);

    // Stage 3: opens a content asset (a path relative to Content/) in the editor that edits it. The material,
    // blueprint, animation graph, blend space, sound cue, UI layout, behavior tree, sequence and particle tools load
    // their document and come to the front; a scene opens in the Scene tool and a .luau script in the Luau editor; a
    // type a plugin or editor script registered goes to its opener. False, with the reason in `error`, when nothing
    // edits that kind -- the same reason is posted to Messages, so a double-click that opens nothing says why.
    bool OpenAsset(const std::string& path, std::string* error = nullptr);

private:
    void RegisterCommands();
    // Runs the Global commands whose chord was pressed this frame; called from DrawWindows, inside a frame.
    void PollShortcuts();
    void DrawDataSafetyWindows();
    void DrawCloseDocumentPrompt();
    void DrawPreferences();
    void DrawProjectHub();
    void DrawShortcutCheatSheet();
    void DrawAbout();

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace aether::editor
