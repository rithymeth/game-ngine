#include "workspace/editor_workspace.h"

#include "workspace/command_palette.h"
#include "workspace/command_registry.h"
#include "core/editor_document.h"
#include "core/document_tabs.h"
#include "core/editor_settings.h"
#include "core/file_dialog.h"
#include "core/notifications.h"
#include "core/recent_projects.h"
#include "core/scene_autosave.h"

#include "ai/bt_editor.h"
#include "ai/nav_panel.h"
#include "anim/anim_graph_editor.h"
#include "anim/anim_viewer.h"
#include "anim/blend_space_editor.h"
#include "audio/cue_editor.h"
#include "audio/mixer_panel.h"
#include "content/content_browser_panel.h"
#include "content/content_drag.h"
#include "ui/reflected_inspector.h"
#include "devtools/console_panel.h"
#include "ui/editor_scripts.h"
#include "ui/notification_overlay.h"
#include "ui/extensions.h"
#include "packaging/build_window.h"
#include "packaging/new_project_panel.h"
#include "packaging/plugins_panel.h"
#include "devtools/crash_reporter.h"
#include "devtools/profiler_panel.h"
#include "graph/blueprint_editor.h"
#include "graph/material_editor.h"
#include "net/net_panels.h"
#include "loc/localization_panel.h"
#include "gameplay/gameplay_debugger_panel.h"
#include "save/save_inspector_panel.h"
#include "sequencer/sequencer_panel.h"
#include "sprite2d/tilemap_panel.h"
#include "sprite2d/sprite_atlas_panel.h"
#include "ui/code_editor.h"
#include "ui/staged_asset_write.h"
#include "uidesign/ui_designer.h"
#include "vfx/vfx_editor.h"
#include "world/procedural_panel.h"
#include "world/scene_panel.h"
#include "ui/builtin_components.h"
#include "world/scene_preview_panel.h"
#include "world/scene_view_panel.h"
#include "world/world_panels.h"

#include "aether/blueprint/nodes.h"
#include "aether/assets/vcs.h"
#include "aether/core/console.h"
#include "aether/core/version.h"
#include "aether/gameplay/gameplay_kit.h"
#include "aether/kit/kit.h"
#include "aether/nav/components.h"
#include "aether/nav/crowd.h"
#include "aether/platform/filesystem.h"
#include "aether/project/project.h"
#include "aether/reflection/serialize.h"
#include "aether/save/save_bag.h"
#include "aether/save/save_system.h"
#include "aether/save/settings.h"
#include "aether/scene/gameplay.h"
#include "aether/scene/components.h"
#include "aether/sprite2d/tilemap.h"
#include "aether/sprite2d/components.h"
#include "aether/streaming/partition.h"

#include <imgui.h>
#include <misc/cpp/imgui_stdlib.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <optional>
#include <unordered_set>
#include <vector>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <shellapi.h>
#endif

namespace aether::editor {

using nlohmann::json;

namespace {

constexpr const char* kLuauSample = R"(-- A door that opens when the player comes near.
local Door = {}

Door.open_distance = 3.0
Door.speed = 2.0

function Door:BeginPlay()
    self.angle = 0
    self.target = 0
    print("Door ready: " .. self.entity:Name())
end

function Door:Tick(dt)
    local player = world:FindPlayer()
    if player then
        local d = (player.position - self.transform.position):Length()
        self.target = d < Door.open_distance and 90 or 0
    end
    self.angle = self.angle + (self.target - self.angle) * math.min(1, dt * Door.speed)
    self.transform.rotation = Quaternion.FromEuler(0, self.angle, 0)
end

return Door
)";

// The floor a navigation sample bakes on: a 20 m square.
bool SampleFloor(const ModelRenderer& m, std::vector<Vec3>& v, std::vector<u32>& i) {
    if (std::strcmp(m.asset_path, "floor") != 0) return false;
    nav::NavGeometry g;
    g.AddPlane(Vec3(0, 0, 0), 10, 10);
    v = g.vertices;
    i = g.indices;
    return true;
}

bool StartsWithNoCase(const char* text, std::string_view prefix) {
    usize k = 0;
    for (; k < prefix.size() && text[k]; ++k) {
        if (std::tolower(static_cast<unsigned char>(text[k])) != std::tolower(static_cast<unsigned char>(prefix[k]))) {
            return false;
        }
    }
    return k == prefix.size();
}

#if !defined(_WIN32)
std::string ShellQuote(const std::string& text) {
    std::string out = "'";
    for (char c : text) out += c == '\'' ? std::string("'\\''") : std::string(1, c);
    out += '\'';
    return out;
}
#endif

// The Content Browser's Reveal in Explorer: shows `path` in the desktop's file manager, selecting it where the
// platform can. False when no file manager could be started.
bool RevealInOSFileManager(const std::filesystem::path& path) {
#if defined(_WIN32)
    const std::wstring args = L"/select,\"" + path.wstring() + L"\"";
    const auto result = reinterpret_cast<std::intptr_t>(
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL));
    return result > 32;
#elif defined(__APPLE__)
    return std::system(("open -R " + ShellQuote(path.string())).c_str()) == 0;
#else
    return std::system(("xdg-open " + ShellQuote(path.parent_path().string())).c_str()) == 0;
#endif
}

bool ContainsNoCase(std::string_view text, std::string_view query) {
    if (query.empty()) return true;
    return std::search(text.begin(), text.end(), query.begin(), query.end(), [](char a, char b) {
        return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
    }) != text.end();
}

// The badge before a tool's name: one letter on its category's colour, so the list reads by shape and colour as well as
// by text (the hierarchy's entity badges work the same way).
ImU32 CategoryColor(std::string_view category) {
    if (category == "Scripting") return IM_COL32(76, 141, 255, 255);
    if (category == "Rendering") return IM_COL32(63, 185, 80, 255);
    if (category == "Animation") return IM_COL32(210, 153, 34, 255);
    if (category == "AI") return IM_COL32(188, 140, 255, 255);
    if (category == "Audio") return IM_COL32(58, 150, 160, 255);
    if (category == "UI") return IM_COL32(247, 120, 186, 255);
    if (category == "Scene") return IM_COL32(139, 148, 158, 255);
    if (category == "World") return IM_COL32(150, 130, 80, 255);
    if (category == "2D") return IM_COL32(70, 170, 200, 255);
    if (category == "Cinematics") return IM_COL32(255, 166, 87, 255);
    if (category == "Data") return IM_COL32(130, 130, 150, 255);
    if (category == "Networking") return IM_COL32(90, 169, 230, 255);
    if (category == "Debug") return IM_COL32(229, 72, 77, 255);
    if (category == "Project") return IM_COL32(200, 170, 90, 255);
    return IM_COL32(110, 110, 118, 255);
}

// The workspaces across the top of the editor, as the concept lays them out: each names one tool and draws a small icon
// for its kind of work. The order is the concept's; Profiler keeps the last place it had.
enum class WorkspaceGlyph { World, Script, Blueprint, Animation, Ai, Audio, Ui, Material, Sequence, Network, Profiler };

struct WorkspaceEntry {
    const char* label;
    const char* tool;     // the tool whose name starts with this
    const char* category; // the tool's category, for the icon's colour
    const char* hint;
    WorkspaceGlyph glyph;
};

constexpr WorkspaceEntry kWorkspaces[] = {
    {"World", "Scene", "Scene", "The scene's hierarchy, viewport and Inspector", WorkspaceGlyph::World},
    {"Script", "Luau", "Scripting", "Luau scripts and code", WorkspaceGlyph::Script},
    {"Blueprint", "Blueprint", "Scripting", "Visual scripting graphs", WorkspaceGlyph::Blueprint},
    {"Animation", "Animation", "Animation", "Animation graphs and blend spaces", WorkspaceGlyph::Animation},
    {"AI", "Behavior Tree", "AI", "Behavior trees and navigation", WorkspaceGlyph::Ai},
    {"Audio", "Sound Cue", "Audio", "Sound cues and the mixer", WorkspaceGlyph::Audio},
    {"UI", "UI Designer", "UI", "UI layouts", WorkspaceGlyph::Ui},
    {"Material", "Material", "Rendering", "Material graphs and particle systems", WorkspaceGlyph::Material},
    {"Sequence", "Sequencer", "Cinematics", "Cinematic sequences and shots", WorkspaceGlyph::Sequence},
    {"Network", "Net", "Networking", "Networking and network play", WorkspaceGlyph::Network},
    {"Profiler", "Profiler", "Debug", "The frame profiler", WorkspaceGlyph::Profiler},
};

// A workspace's icon, drawn rather than loaded: a globe, a page of code, three connected nodes, a play head, a chip with
// legs, a speaker, a window, a lit sphere, a film strip, two network nodes and a bar chart.
void DrawWorkspaceGlyph(ImDrawList* draw, WorkspaceGlyph glyph, const ImVec2& centre, f32 size, ImU32 color) {
    const f32 r = size * 0.5f;
    const ImVec2 min(centre.x - r, centre.y - r), max(centre.x + r, centre.y + r);
    switch (glyph) {
        case WorkspaceGlyph::World:
            draw->AddCircle(centre, r, color, 16, 1.4f);
            draw->AddLine(ImVec2(centre.x, min.y), ImVec2(centre.x, max.y), color, 1.2f);
            draw->AddLine(ImVec2(min.x, centre.y), ImVec2(max.x, centre.y), color, 1.2f);
            break;
        case WorkspaceGlyph::Script:
            draw->AddRect(ImVec2(min.x + r * 0.4f, min.y), ImVec2(max.x - r * 0.4f, max.y), color, 1.5f, 0, 1.2f);
            draw->AddLine(ImVec2(centre.x - r * 0.2f, centre.y - r * 0.3f), ImVec2(centre.x + r * 0.3f, centre.y - r * 0.3f), color, 1.2f);
            draw->AddLine(ImVec2(centre.x - r * 0.2f, centre.y + r * 0.1f), ImVec2(centre.x + r * 0.3f, centre.y + r * 0.1f), color, 1.2f);
            draw->AddLine(ImVec2(centre.x - r * 0.2f, centre.y + r * 0.5f), ImVec2(centre.x + r * 0.1f, centre.y + r * 0.5f), color, 1.2f);
            break;
        case WorkspaceGlyph::Blueprint: {
            const f32 node = r * 0.55f;
            draw->AddRectFilled(ImVec2(min.x, min.y), ImVec2(min.x + node, min.y + node), color, 1.0f);
            draw->AddRect(ImVec2(max.x - node, max.y - node), ImVec2(max.x, max.y), color, 1.0f);
            draw->AddLine(ImVec2(min.x + node, min.y + node), ImVec2(max.x - node, max.y - node), color, 1.2f);
            break;
        }
        case WorkspaceGlyph::Animation:
            draw->AddTriangleFilled(ImVec2(min.x + r * 0.4f, min.y), ImVec2(min.x + r * 0.4f, max.y), ImVec2(max.x - r * 0.2f, centre.y), color);
            break;
        case WorkspaceGlyph::Ai:
            draw->AddRect(ImVec2(min.x + r * 0.3f, min.y + r * 0.3f), ImVec2(max.x - r * 0.3f, max.y - r * 0.3f), color, 1.0f, 0, 1.2f);
            for (f32 offset : {-r * 0.45f, r * 0.45f}) {
                draw->AddLine(ImVec2(centre.x + offset, min.y), ImVec2(centre.x + offset, min.y + r * 0.3f), color, 1.0f);
                draw->AddLine(ImVec2(centre.x + offset, max.y - r * 0.3f), ImVec2(centre.x + offset, max.y), color, 1.0f);
            }
            break;
        case WorkspaceGlyph::Audio:
            draw->AddRectFilled(ImVec2(min.x, centre.y - r * 0.3f), ImVec2(min.x + r * 0.45f, centre.y + r * 0.3f), color);
            draw->AddTriangleFilled(ImVec2(min.x + r * 0.4f, centre.y - r * 0.7f), ImVec2(min.x + r * 0.4f, centre.y + r * 0.7f),
                                    ImVec2(centre.x + r * 0.1f, centre.y), color);
            for (int arc = 1; arc <= 2; ++arc) {
                draw->PathArcTo(ImVec2(centre.x + r * 0.1f, centre.y), r * 0.35f * static_cast<f32>(arc), -0.8f, 0.8f, 6);
                draw->PathStroke(color, 0, 1.1f);
            }
            break;
        case WorkspaceGlyph::Ui:
            draw->AddRect(min, max, color, 1.5f, 0, 1.2f);
            draw->AddRectFilled(ImVec2(min.x + r * 0.35f, min.y + r * 0.35f), ImVec2(centre.x + r * 0.2f, centre.y + r * 0.1f), color);
            break;
        case WorkspaceGlyph::Material:
            draw->AddCircleFilled(centre, r, color, 16);
            draw->AddCircle(ImVec2(centre.x - r * 0.3f, centre.y - r * 0.3f), r * 0.25f, IM_COL32(255, 255, 255, 200), 8, 1.0f);
            break;
        case WorkspaceGlyph::Sequence:
            draw->AddRect(min, max, color, 1.0f, 0, 1.2f);
            draw->AddLine(ImVec2(centre.x - r * 0.45f, min.y), ImVec2(centre.x - r * 0.45f, max.y), color, 1.0f);
            draw->AddLine(ImVec2(centre.x + r * 0.45f, min.y), ImVec2(centre.x + r * 0.45f, max.y), color, 1.0f);
            break;
        case WorkspaceGlyph::Network: {
            const ImVec2 a(min.x + r * 0.3f, max.y - r * 0.3f), b(max.x - r * 0.3f, min.y + r * 0.3f), c(centre.x + r * 0.2f, max.y - r * 0.1f);
            draw->AddLine(a, b, color, 1.2f);
            draw->AddLine(b, c, color, 1.2f);
            for (const ImVec2& node : {a, b, c}) draw->AddCircleFilled(node, r * 0.28f, color);
            break;
        }
        case WorkspaceGlyph::Profiler:
            draw->AddLine(ImVec2(min.x, max.y), ImVec2(max.x, max.y), color, 1.2f);
            draw->AddRectFilled(ImVec2(min.x + r * 0.1f, centre.y + r * 0.1f), ImVec2(min.x + r * 0.5f, max.y), color);
            draw->AddRectFilled(ImVec2(centre.x - r * 0.2f, min.y + r * 0.3f), ImVec2(centre.x + r * 0.2f, max.y), color);
            draw->AddRectFilled(ImVec2(max.x - r * 0.5f, centre.y), ImVec2(max.x - r * 0.1f, max.y), color);
            break;
    }
}

// An editor script (§26.5): a panel, a menu item and an asset type. Written
// into a sample project that doesn't have it yet (an older one gains it).
void WriteSampleEditorScript(const std::filesystem::path& content) {
    namespace stdfs = std::filesystem;
    std::error_code ec;
    if (stdfs::exists(content / "Editor" / "Hello.luau", ec)) return;
    stdfs::create_directories(content / "Editor", ec);
    std::ofstream(content / "Editor" / "Hello.luau", std::ios::binary) << R"(-- An editor script: Content/Editor/*.luau runs when the project opens.
local clicks = 0
local scale = 1.0
local note = "type here"

editor.AddPanel("Hello Panel", function()
    ui.Text("This panel is a Luau editor script.")
    if ui.Button("Click me") then
        clicks += 1
        editor.Log("clicked " .. clicks)
    end
    ui.SameLine()
    ui.Text("clicks: " .. clicks)
    scale = ui.SliderFloat("Scale", scale, 0, 4)
    note = ui.InputText("Note", note)
end)

editor.AddMenuItem("Tools/Hello/Say hello", function()
    editor.Log("Hello from an editor script")
end, "Ctrl+Shift+H")

editor.AddAssetType("Dialogue", ".dialogue", "{\"lines\": []}\n")
)";
}

} // namespace

struct EditorWorkspace::Impl {
    struct Tool {
        std::string name;
        std::string category;
        std::string description; // what the tool is for; drawn under its name
        std::function<void()> draw;
        bool window_open = false;
        bool extension = false; // a panel an extension registered
    };
    // Declared first, so they outlive the plugins' editor modules, which
    // register into the registry and remove themselves at shutdown.
    ExtensionRegistry extensions;
    EditorScripts editor_scripts{extensions};
    u64 extensions_seen = 0;
    std::vector<Tool> tools;
    std::string palette_query; // Phase 43.5: the command palette's search box
    const assets::AssetDatabase* asset_database = nullptr; // what the palette searches (may be null)
    std::function<void(const std::string&)> asset_opener;  // what it does with a chosen asset
    usize selected = 0;
    std::array<char, 128> tool_filter{};
    std::vector<WorkspaceTab> workspace_tabs; // what DrawWorkspaceStrip last laid out
    StripPlay strip_play;                     // the strip's Play chip and its neighbours, as last drawn
    CommandSearchBox command_search;          // the menu bar's search box, as last drawn
    MenuChip project_chip;                    // the menu bar's project chip, as last drawn
    MenuChip avatar;                          // the menu bar's avatar, as last drawn
    std::string user_initials;                // empty until asked for, so the environment is read once
    bool palette_focus = false;               // the palette's own box has not taken the keyboard yet this open
    bool palette_submit = false;              // Enter in the menu bar search, consumed by the palette

    // Scripting.
    std::unique_ptr<BlueprintDocument> blueprint_doc;
    std::unique_ptr<BlueprintEditor> blueprint_editor;
    std::unique_ptr<CodeDocument> script_doc;
    CodeEditorState script_state;
    // Rendering.
    std::unique_ptr<MaterialDocument> material_doc;
    std::unique_ptr<MaterialEditor> material_editor;
    std::unique_ptr<ParticleSystemDocument> particle_doc;
    std::unique_ptr<ParticleEditor> particle_editor;
    // Animation.
    std::unique_ptr<AnimGraphDocument> anim_doc;
    std::unique_ptr<AnimGraphEditor> anim_editor;
    std::unique_ptr<BlendSpaceDocument> blend_doc;
    std::unique_ptr<BlendSpaceEditor> blend_editor;
    anim::Skeleton skeleton;
    anim::AnimationClip clip;
    std::unique_ptr<ClipViewer> clip_viewer;
    // AI.
    std::unique_ptr<BehaviorTreeDocument> bt_doc;
    std::unique_ptr<BehaviorTreeEditor> bt_editor;
    World nav_level;
    std::unique_ptr<nav::NavWorld> nav_world;
    std::unique_ptr<nav::NavCrowd> nav_crowd;
    std::unique_ptr<NavigationPanel> nav_panel;
    // Audio.
    std::unique_ptr<SoundCueDocument> cue_doc;
    std::unique_ptr<SoundCueEditor> cue_editor;
    std::unique_ptr<audio::Mixer> mixer;
    std::unique_ptr<MixerPanel> mixer_panel;
    // UI.
    std::unique_ptr<UILayoutDocument> ui_doc;
    std::unique_ptr<UIDesigner> ui_designer;
    // 2D.
    std::unique_ptr<TilemapEditDocument> tilemap_doc;
    std::unique_ptr<TilemapPanel> tilemap_panel;
    SpriteAtlasPanel sprite_atlas_panel;
    std::filesystem::path tilemap_project; // project owning the asset opened in the Tilemap tool
    // Cinematics.
    World sequence_level;
    GuidIndex sequence_guids;
    std::unique_ptr<SequenceDocument> sequence_doc;
    std::unique_ptr<SequencerPanel> sequencer_panel;
    // Data.
    std::filesystem::path save_sample_dir;
    std::unique_ptr<SaveInspectorDocument> save_doc;
    std::unique_ptr<SaveInspectorPanel> save_panel;
    std::filesystem::path loc_sample_dir;
    std::unique_ptr<LocalizationDocument> loc_doc;
    std::unique_ptr<LocalizationPanel> loc_panel;
    // Gameplay.
    World gameplay_sample;
    gas::EffectLibrary gameplay_effects;
    gas::AbilityLibrary gameplay_abilities;
    std::unique_ptr<GameplayDebuggerDocument> gameplay_doc;
    std::unique_ptr<GameplayDebuggerPanel> gameplay_panel;
    EditorWorkspace::GameplaySource gameplay_source;
    std::function<EditorWorkspace::GameplaySource()> gameplay_source_provider;
    // World.
    terrain::TerrainData terrain_data;
    terrain::TerrainSettings terrain_settings;
    std::unique_ptr<TerrainEditDocument> terrain_doc;
    std::unique_ptr<TerrainToolPanel> terrain_panel;
    terrain::FoliageLayer foliage_layer;
    std::unique_ptr<FoliagePaintDocument> foliage_doc;
    std::unique_ptr<FoliagePanel> foliage_panel;
    std::unique_ptr<ProceduralWorldDocument> procedural_doc;
    std::unique_ptr<ProceduralWorldPanel> procedural_panel;
    std::unique_ptr<FileDialog> file_dialog = CreateNativeFileDialog();
    // A test's stand-in for the platform, which the workspace must not own.
    FileDialog* picker_override = nullptr;
    FileDialog* Picker() const { return picker_override != nullptr ? picker_override : file_dialog.get(); }
    std::unique_ptr<ScenePanel> scene_panel;
    // Stage 1: the hub's list of projects, its path field for platforms without a picker, and what it last said.
    RecentProjects recents;
    std::filesystem::path recents_file = RecentProjects::DefaultConfigDir() / "recent_projects.json";
    std::string hub_status;
    std::string hub_path;
    EditorWorkspace* owner = nullptr; // set once the workspace exists; the hub's flag lives on it
    SceneViewPanel scene_view;
    std::unique_ptr<ScenePreviewPanel> scene_preview;
    std::unique_ptr<SplineEditDocument> spline_doc;
    std::unique_ptr<SplinePanel> spline_panel;
    streaming::PartitionResult partition;
    World streamed_world;
    std::unique_ptr<streaming::WorldStreamer> streamer;
    std::unique_ptr<WorldPartitionPanel> partition_panel;
    // Networking.
    World net_level;
    std::unique_ptr<NetPlaySession> net_session;
    std::unique_ptr<NetPlayPanel> net_panel;
    std::unique_ptr<NetProfilerPanel> net_profiler;
    // Debug.
    Console console;
    std::unique_ptr<ConsolePanel> console_panel;
    std::unique_ptr<ProfilerPanel> profiler_panel;
    std::unique_ptr<CrashReporterDialog> crash_dialog;
    // Project.
    std::filesystem::path project_file;
    std::string branch;               // the status bar's source-control branch; asked of git, not recomputed per frame
    bool branch_synced = true;        // no uncommitted changes under the project, from the same query
    bool branch_injected = false;     // a host set it, so RefreshSourceControl leaves it alone
    std::string backend_label;        // the host's renderer name for the status bar's platform segment
    StatusBarRects status_rects;      // the bar's right-end rectangle, as last drawn
    // Stage 1: the open documents as tabs, and the close prompt for one with unsaved changes.
    DocumentTabs document_tabs;
    EditorDocument* closing_document = nullptr;
    bool close_prompt = false;
    bool close_prompt_opened = false; // OpenPopup once, not every frame while the modal is up
    std::string close_error;
    CommandRegistry commands;
    NotificationService notifications;
    std::unordered_set<std::string> reported_runtime_errors; // the play session's errors Messages already lists, by text and target
    double clock = 0.0; // seconds since the workspace was made; Update() advances it and expires toasts
    EditorSettings editor_settings = EditorSettings::Load(EditorSettings::DefaultFile());
    SceneAutosaves autosaves;
    f32 autosave_elapsed = 0.0f;
    bool autosave_dirty_seen = false; // the document was unsaved at the last tick, so a clean tick has a slot to remove
    bool HasUnsavedTilemap() const {
        return tilemap_doc && !tilemap_doc->TilemapFile().empty() && tilemap_doc->dirty();
    }
    // One row of the quit prompt. `commit` writes that document; false leaves it dirty and fills `error`.
    struct QuitChoice {
        std::string kind;
        std::string label;
        bool save = true;
        std::function<bool(std::string*)> commit;
    };
    std::vector<QuitChoice> FindUnsaved() const;
    std::vector<QuitChoice> quit_choices;
    std::filesystem::path script_file; // the .luau open in the script editor; empty for the sample
    std::filesystem::path script_project;
    std::string script_save_error;
    std::string quit_error;
    bool quit_prompt = false;
    bool quit_prompt_opened = false; // OpenPopup once, not every frame while the modal is up
    bool recovery_prompt = false;
    bool recovery_prompt_opened = false;
    bool recovery_offered = false;
    SceneAutosaveSlot recovery_slot;
    std::unique_ptr<ProjectSettingsPanel> project_settings;
    std::unique_ptr<BuildPackageWindow> build_window;
    std::unique_ptr<PluginsPanel> plugins_panel;
    std::unique_ptr<ContentBrowserPanel> content_browser;
    NewProjectPanel new_project;
    plugin::PluginManager plugins; // the project's, with their modules started

    explicit Impl(std::filesystem::path project) : project_file(std::move(project)) {
        CrashConfig crash_config;
        crash_config.directory = RecentProjects::DefaultCrashReportDir().string();
        crash_config.app_name = "AetherEditor";
        crash_config.build = kEngineVersion;
        std::string crash_error;
        if (!CrashHandler::Install(crash_config, &crash_error))
            AETHER_LOG_WARN("Crash", "Crash reports are unavailable: %s", crash_error.c_str());
        else if (!project_file.empty())
            CrashHandler::SetContext("project", project_file.stem().string());
        extensions.MakeActive();
        RegisterEditorComponents(); // so a scene that uses any module's components opens (an unknown component is refused, not dropped)
        recents.Load(recents_file);
        BuildBlueprint();
        BuildScript();
        BuildMaterial();
        BuildParticles();
        BuildAnimation();
        BuildBehaviorTree();
        BuildNavigation();
        BuildAudio();
        BuildUI();
        BuildWorld();
        BuildTilemap();
        BuildSequencer();
        BuildSaveInspector();
        BuildLocalization();
        BuildGameplay();
        BuildNetworking();
        BuildDebug();
        BuildProject();

        // The sample documents are the tools' initial state, not unsaved work: without this a double-click on an
        // asset of that kind would be refused until the sample was saved somewhere.
        anim_doc->MarkSaved();
        blend_doc->MarkSaved();
        cue_doc->MarkSaved();
        ui_doc->MarkSaved();
        bt_doc->MarkSaved();
        terrain_doc->MarkSaved();
        foliage_doc->MarkSaved();

        tools = {
            {"Blueprint - BP_Door", "Scripting", "Graph the door's events, variables and functions; play and debug it.",
             [this] { blueprint_editor->Draw(); }},
            {"Luau Script - door.luau", "Scripting", "Write door.luau with syntax highlighting and diagnostics.",
             [this] { DrawScript(); }},
            {"Material - M_Lit", "Rendering", "Build M_Lit from nodes: textures, maths and the material's output.",
             [this] { material_editor->Draw(); }},
            {"Particle System - PS_Sparks", "Rendering", "Tune the sparks emitter's spawn, life and rendering modules.",
             [this] { particle_editor->Draw(); }},
            {"Animation - ABP_Character", "Animation", "Edit the anim graph, state machine, blend spaces and clips.",
             [this] { DrawAnimation(); }}, // graph, blend space, clip,
            {"Behavior Tree - BT_Guard", "AI", "Lay out the guard's logic: sequences, selectors, tasks and decorators.",
             [this] { bt_editor->Draw(); }},
            {"Navigation", "AI", "Bake and inspect the navigation mesh for the open scene.",
             [this] { nav_panel->Draw(); }},
            {"Sound Cue - SC_Blip", "Audio", "Wire the blip cue's sound nodes and mix settings.",
             [this] { cue_editor->Draw(); }},
            {"Mixer", "Audio", "Balance buses, gains and effects for the running mix.",
             [this] { mixer_panel->Draw(); }},
            {"UI Designer - WBP_MainMenu", "UI", "Lay out the menu: widgets, anchors, styling and events.",
             [this] { ui_designer->Draw(); }},
            {"Scene", "Scene", "The open scene: its hierarchy, viewport and Inspector, with Play controls.",
             [this] { scene_panel->Draw(); }},
            {"Scene View", "Scene", "Fly around the 3D scene; select and transform entities in it.",
             [this] { scene_view.Draw(scene_panel->Document(), &scene_panel->ModelBounds(), scene_panel->ContentRoot(), true, scene_panel->ContentIndex()); }},
            {"Render Preview", "Scene", "See the saved scene as the game draws it, from its camera.",
             [this] { scene_preview->Draw(); }},
            {"Terrain", "World", "Sculpt and paint the landscape: raise, lower, smooth, flatten, paint layers.",
             [this] { terrain_panel->Draw(); }},
            {"Foliage", "World", "Scatter grass, flowers and trees over the terrain.",
             [this] { foliage_panel->Draw(); }},
            {"Procedural World", "World", "Generate terrain, biomes and scatter from procedural rules.",
             [this] { procedural_panel->Draw(); }},
            {"Spline", "World", "Draw and edit splines, roads and paths, then place them.",
             [this] { spline_panel->Draw(); }},
            {"World Partition", "World", "Stream the world in cells and inspect what is loaded.",
             [this] { partition_panel->Draw(); }},
            {"Tilemap - Level 1", "2D", "Paint tiles and collisions on Level 1's grid.",
             [this] {
                 const auto* database = content_browser ? content_browser->Database() : nullptr;
                 if (database && !tilemap_doc->TilemapFile().empty() && ImGui::SmallButton("Reload tileset image"))
                     tilemap_panel->LoadTexturePreview(*database);
                 tilemap_panel->Draw();
             }},
            {"Sprite Atlas", "2D", "Preview sprite sheets or apply a frame or clip to the selected scene Sprite.",
             [this] { sprite_atlas_panel.Draw(&scene_panel->Document()); }},
            {"Sequencer - Intro", "Cinematics", "Animate the intro on a timeline of tracks and keys.",
             [this] { sequencer_panel->Draw(); }},
            {"Save Inspector", "Data", "Inspect and edit the game's save data.",
             [this] { save_panel->Draw(); }},
            {"Localization", "Data", "Manage translatable text and the strings for each language.",
             [this] { loc_panel->Draw(); }},
            {"Gameplay Debugger", "Debug", "Inspect gameplay attributes, effects, abilities and tags.",
             [this] {
                 const auto source = gameplay_source_provider ? gameplay_source_provider() : gameplay_source;
                 gameplay_doc->SetWorld(source.world ? source.world : &gameplay_sample);
                 gameplay_doc->Select(source.world ? source.selected : kNullEntity);
                 gameplay_doc->SetSystems(source.world ? source.attributes : nullptr, source.world ? source.effects : nullptr,
                                          source.world ? source.abilities : nullptr);
                 gameplay_doc->SetLibraries(source.world ? source.effect_library : &gameplay_effects,
                                            source.world ? source.ability_library : &gameplay_abilities);
                 ImGui::TextDisabled("%s", source.world ? "Attached gameplay world." : "Sample data only. No project gameplay world is attached.");
                 gameplay_panel->Draw(source.world_generation);
                 // The provider may replace its world on the next game tick. Do not retain borrowed pointers.
                 gameplay_doc->SetWorld(nullptr);
                 gameplay_doc->Select(kNullEntity);
                 gameplay_doc->SetSystems(nullptr, nullptr, nullptr);
                 gameplay_doc->SetLibraries(nullptr, nullptr);
             }},
            {"Net Play", "Networking", "Host or join a session and watch network traffic.",
             [this] { net_panel->Draw(); }},
            {"Net Profiler", "Networking", "Profile replication bandwidth and RPC timing.",
             [this] { net_profiler->Draw(); }},
            {"Console", "Debug", "Run console commands and read the engine log; a play session starts it clean.",
             [this] { console_panel->Draw(scene_panel->Document().PlayState() != PlaySession::State::Editing); }},
            {"Profiler", "Debug", "Sample frame time by system and see where it goes.",
             [this] { profiler_panel->Draw(); }},
            {"Messages", "Debug", "Everything the editor reported, with the tool that reported it.",
             [this] { DrawMessages(); }},
            {"Crash Reports", "Debug", "Read the last crash's report and call stack.",
             [this] { DrawCrashReports(); }},
            {"Content Browser", "Project", "Browse, import and organise the project's assets.",
             [this] {
                 if (content_browser) {
                     content_browser->Draw();
                 } else {
                     ImGui::TextDisabled("No project is open.");
                 }
             }},
            {"New Project", "Project", "Start a project from a template.",
             [this] { new_project.Draw(); }},
            {"Project Settings", "Project", "The project's plugins, renderer, input and window settings.",
             [this] { DrawProjectTool(true); }},
            {"Build and Package", "Project", "Cook the project and package a runnable build.",
             [this] { DrawProjectTool(false); }},
            {"Plugins", "Project", "Turn the project's plugins on and off.",
             [this] {
                 if (plugins_panel) {
                     plugins_panel->Draw();
                 } else {
                     ImGui::TextDisabled("No project is open.");
                 }
             }},
        };
        // The scene panel matches its own keys through the same table the menus read, and draws the Scene View between its
        // hierarchy and its Inspector, as the concept lays the level editor out.
        scene_panel->SetCommands(&commands);
        scene_panel->SetSceneView(&scene_view);
        // A project opens on the level editor rather than on whichever tool happens to be first: the scene's hierarchy,
        // viewport and Inspector, which is the screen the concept draws. A remembered or requested tool replaces it later.
        for (usize i = 0; i < tools.size(); ++i) {
            if (tools[i].name == "Scene") {
                selected = i;
                break;
            }
        }
        document_tabs.Open(scene_panel->Document()); // the first tab; the scene stays open as long as it is the last
    }

    void BuildBlueprint() {
        bp::Blueprint blueprint;
        bp::Variable open;
        open.name = "IsOpen";
        open.type = bp::PinType::Of(bp::ValueType::Bool);
        open.default_value = false;
        blueprint.variables = {open};
        bp::Graph g;
        g.name = "EventGraph";
        bp::GraphBuilder b(g);
        const auto begin = b.Add("Event.BeginPlay", json::object(), 0, 0);
        const auto branch = b.Add("Flow.Branch", json::object(), 280, 0);
        const auto get = b.Add("Var.Get:IsOpen", json::object(), 80, 150);
        const auto print = b.Add("Debug.Print", json::object(), 560, 0);
        b.Connect(begin, "then", branch, "exec")
            .Connect(get, "value", branch, "condition")
            .Connect(branch, "false", print, "exec");
        const auto tick = b.Add("Event.Tick", json::object(), 0, 260);
        const auto mul = b.Add("Math.Multiply:float", json::object(), 280, 330);
        const auto set = b.Add("Var.Set:IsOpen", json::object(), 560, 260);
        b.Connect(tick, "then", set, "exec").Connect(tick, "delta_seconds", mul, "a");
        blueprint.graphs.push_back(g);
        blueprint_doc = std::make_unique<BlueprintDocument>(blueprint);
        blueprint_editor = std::make_unique<BlueprintEditor>(*blueprint_doc);
    }

    void BuildScript() { script_doc = std::make_unique<CodeDocument>(kLuauSample); }

    bool HasUnsavedScript() const { return script_doc && !script_file.empty() && script_doc->Dirty(); }

    bool SaveScript(std::string* error) {
        if (!HasUnsavedScript()) return true;
        if (!WriteStagedAsset(script_file, script_doc->Text())) {
            if (error) *error = "Can't write " + script_file.string() + ".";
            return false;
        }
        script_doc->MarkSaved();
        return true;
    }

    void DrawScript() {
        if (!script_file.empty()) {
            ImGui::BeginDisabled(!HasUnsavedScript());
            if (ImGui::Button("Save Script")) {
                script_save_error.clear();
                SaveScript(&script_save_error);
            }
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::TextUnformatted(script_file.filename().string().c_str());
            if (!script_save_error.empty() && HasUnsavedScript()) ImGui::TextWrapped("%s", script_save_error.c_str());
        }
        DrawCodeEditor("##luau", *script_doc, script_state);
    }

    void BuildMaterial() {
        using mat::PinType;
        mat::Material m;
        m.parameters.push_back({"Albedo", PinType::Texture, {}, "guid", ""});
        m.parameters.push_back({"Tint", PinType::Float3, {1, 0.85f, 0.7f, 0}, "", "Surface"});
        m.parameters.push_back({"Roughness", PinType::Float, {0.5f, 0, 0, 0}, "", "Surface"});
        m.parameters.push_back({"Metallic", PinType::Float, {0.1f, 0, 0, 0}, "", "Surface"});
        const auto out = m.Add("Material.Output", {}, 760, 0);
        const auto tex = m.Add("Param.Texture:Albedo", {}, 0, 0);
        const auto sample = m.Add("Texture.Sample", {}, 200, 0);
        const auto mul = m.Add("Math.Multiply", {}, 470, 0);
        const auto tint = m.Add("Param.Vector:Tint", {}, 200, 190);
        const auto rough = m.Add("Param.Scalar:Roughness", {}, 470, 230);
        const auto metal = m.Add("Param.Scalar:Metallic", {}, 470, 330);
        m.Connect(tex, "value", sample, "texture").Connect(sample, "rgb", mul, "a").Connect(tint, "value", mul, "b");
        m.Connect(mul, "result", out, "BaseColor")
            .Connect(rough, "value", out, "Roughness")
            .Connect(metal, "value", out, "Metallic");
        material_doc = std::make_unique<MaterialDocument>(m);
        material_editor = std::make_unique<MaterialEditor>(*material_doc);
    }

    void BuildParticles() {
        particle_doc = std::make_unique<ParticleSystemDocument>();
        particle_editor = std::make_unique<ParticleEditor>(*particle_doc);
    }

    void BuildAnimation() {
        using namespace aether::anim;
        anim_doc = std::make_unique<AnimGraphDocument>();
        AnimGraphDocument& doc = *anim_doc;
        doc.AddVariable(VarType::Float);
        doc.RenameVariable("NewVar", "Speed");
        doc.AddVariable(VarType::Bool);
        doc.RenameVariable("NewVar", "IsFalling");
        const u32 slot = doc.AddNode(AnimNodeKind::Slot, 420, 0);
        u32 machine_node = 0;
        const std::string machine = doc.AddMachine(100, 0, &machine_node);
        doc.ConnectPose(machine_node, slot, 0);
        doc.SetOutput(slot);
        doc.AddState(machine, 0, 0);
        doc.AddState(machine, 320, -60);
        doc.AddState(machine, 320, 140);
        doc.RenameState(machine, "State", "Idle");
        doc.RenameState(machine, "State_1", "Walk");
        doc.RenameState(machine, "State_2", "Fall");
        const i32 walk = doc.AddTransition(machine, 0, 1);
        doc.Edit("Condition", [&](AnimGraph& g) {
            g.machines[0].transitions[static_cast<usize>(walk)].conditions.push_back(
                {"Speed", CompareOp::Greater, 0.1f});
        });
        const i32 idle = doc.AddTransition(machine, 1, 0);
        doc.Edit("Condition", [&](AnimGraph& g) {
            g.machines[0].transitions[static_cast<usize>(idle)].conditions.push_back({"Speed", CompareOp::Less, 0.1f});
        });
        doc.AddTransition(machine, 1, 2);
        doc.AddTransition(machine, 2, 0);
        doc.Edit("Clips", [&](AnimGraph& g) {
            const auto& states = g.machines[0].states;
            for (AnimNode& n : g.nodes) {
                if (n.kind != AnimNodeKind::Clip) continue;
                n.asset = n.id == states[0].pose ? "Idle" : n.id == states[1].pose ? "Walk" : "Fall";
            }
        });
        anim_editor = std::make_unique<AnimGraphEditor>(doc);
        anim_editor->OpenTab(machine);

        BlendSpace space;
        space.dimensions = 2;
        space.x = {"Right", -1, 1};
        space.y = {"Forward", 0, 2};
        blend_doc = std::make_unique<BlendSpaceDocument>(space);
        blend_doc->AddSample("Idle", 0, 0);
        blend_doc->AddSample("Walk_Fwd", 0, 1);
        blend_doc->AddSample("Run_Fwd", 0, 2);
        blend_doc->AddSample("Strafe_L", -1, 1);
        blend_doc->AddSample("Strafe_R", 1, 1);
        blend_editor = std::make_unique<BlendSpaceEditor>(*blend_doc);
        blend_editor->preview_x = 0.3f;
        blend_editor->preview_y = 1.4f;

        skeleton.bones = {{"root", -1, {}, Mat4::Identity()},  {"spine", 0, {}, Mat4::Identity()},
                          {"arm_l", 1, {}, Mat4::Identity()},  {"hand_l", 2, {}, Mat4::Identity()},
                          {"arm_r", 1, {}, Mat4::Identity()},  {"leg_l", 0, {}, Mat4::Identity()},
                          {"leg_r", 0, {}, Mat4::Identity()}};
        clip.duration = 1.2f;
        clip.tracks.resize(skeleton.bones.size());
        clip.tracks[2].translation.times = {0.0f, 0.3f, 0.6f, 0.9f, 1.2f};
        clip.tracks[2].translation.values = {Vec3(0, 0, 0), Vec3(0, 1.5f, 0), Vec3(0, 0.2f, 0), Vec3(0, 1.2f, 0),
                                             Vec3(0, 0, 0)};
        clip.notifies = {{"Footstep_L", 0.3f}, {"Footstep_R", 0.9f}};
        clip_viewer = std::make_unique<ClipViewer>(skeleton, clip);
        clip_viewer->selected_bone = 2;
        clip_viewer->SetTime(0.45f);
    }

    // The graph above, with the blend space and the clip side by side under it.
    void DrawAnimation() {
        const ImVec2 avail = ImGui::GetContentRegionAvail();
        if (ImGui::BeginChild("##graph", ImVec2(avail.x, avail.y * 0.6f), ImGuiChildFlags_Borders)) {
            anim_editor->Draw();
        }
        ImGui::EndChild();
        if (ImGui::BeginChild("##blend", ImVec2(avail.x * 0.55f, 0), ImGuiChildFlags_Borders)) {
            blend_editor->Draw();
        }
        ImGui::EndChild();
        ImGui::SameLine();
        if (ImGui::BeginChild("##clip", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
            clip_viewer->Draw();
        }
        ImGui::EndChild();
    }

    void BuildBehaviorTree() {
        bt_doc = std::make_unique<BehaviorTreeDocument>();
        BehaviorTreeDocument& bt = *bt_doc;
        bt.AddKey("Enemy", ai::BlackboardType::Entity);
        bt.AddKey("Health", ai::BlackboardType::Float);
        bt.AddNode({}, ai::BtNodeType::Sequence, 0);
        bt.AddNode({0}, ai::BtNodeType::MoveTo);
        bt.SetNodeField({0, 0}, "key", "Enemy");
        bt.AddNode({0}, ai::BtNodeType::Log);
        bt.AddDecorator({0}, ai::BtDecoratorType::BlackboardCondition);
        bt.AddNode({}, ai::BtNodeType::Wait);
        bt_editor = std::make_unique<BehaviorTreeEditor>(bt);
    }

    // A floor with a crate on it, baked.
    void BuildNavigation() {
        ModelRenderer floor;
        SetModelPath(floor, "floor");
        nav_level.CreateEntity(Transform{}, floor);
        nav_level.CreateEntity(Transform{Vec3(3, 0.5f, 3), Quaternion::Identity()}, NavObstacle{});
        nav_world = std::make_unique<nav::NavWorld>(nav_level, SampleFloor);
        nav_crowd = std::make_unique<nav::NavCrowd>(nav_level, *nav_world);
        nav_panel = std::make_unique<NavigationPanel>(nav_level, *nav_world, nav_crowd.get());
        nav_panel->Bake();
    }

    void BuildAudio() {
        cue_doc = std::make_unique<SoundCueDocument>();
        cue_doc->SetSounds({"blip", "hum"});
        const u32 random = cue_doc->AddNode(audio::CueNodeType::Random, 300, 0);
        const u32 a = cue_doc->AddNode(audio::CueNodeType::Wave, 0, 0, "blip");
        const u32 b = cue_doc->AddNode(audio::CueNodeType::Wave, 0, 100, "hum");
        cue_doc->Connect(a, random, 0);
        cue_doc->Connect(b, random, 1);
        cue_editor = std::make_unique<SoundCueEditor>(*cue_doc);
        mixer = std::make_unique<audio::Mixer>(48000);
        mixer->AddDefaultBuses();
        mixer_panel = std::make_unique<MixerPanel>(*mixer);
    }

    void BuildUI() {
        ui_doc = std::make_unique<UILayoutDocument>();
        const auto play = ui_doc->AddWidget("Button", {});
        const auto quit = ui_doc->AddWidget("Button", {});
        if (play) {
            ui_doc->Rename(*play, "Play");
            if (const auto label = ui_doc->AddWidget("Text", *play)) ui_doc->SetProperty(*label, "text", "Play");
        }
        if (quit) {
            ui_doc->Rename(*quit, "Quit");
            if (const auto label = ui_doc->AddWidget("Text", *quit)) ui_doc->SetProperty(*label, "text", "Quit");
        }
        ui_designer = std::make_unique<UIDesigner>(*ui_doc);
    }

    // A small platform level over an 8x4-tile sheet: tiles 16-31 are the
    // ground autotile's sixteen shapes, all solid.
    void BuildTilemap() {
        using namespace aether::sprite2d;
        Tileset tileset;
        tileset.texture_width = 128;
        tileset.texture_height = 64;
        tileset.tile_width = tileset.tile_height = 16;
        std::array<i32, 16> shapes;
        for (int m = 0; m < 16; ++m) {
            shapes[static_cast<usize>(m)] = 16 + m;
            tileset.SetSolid(16 + m, true);
        }
        const usize ground = tileset.AddAutotile("Ground", shapes);
        tileset.SetSolid(8, true); // a crate
        TilemapData map;
        map.Resize(24, 14);
        map.AddLayer("Ground");
        map.AddLayer("Decor");
        map.layers[1].collides = false;
        map.Fill(0, 0, 0, 23, 1, AutotileCell(ground));
        map.Fill(0, 6, 4, 11, 4, AutotileCell(ground));
        map.Fill(0, 14, 7, 19, 7, AutotileCell(ground));
        map.Set(0, 3, 2, 8);
        map.Set(1, 8, 2, 4);
        map.Set(1, 15, 8, 5);
        tilemap_doc = std::make_unique<TilemapEditDocument>(std::move(map), std::move(tileset));
        tilemap_doc->brush = AutotileCell(ground);
        tilemap_panel = std::make_unique<TilemapPanel>(*tilemap_doc);
    }

    // A small cutscene over a door and a light: the door slides open (a
    // position curve) while a marker event fires and the light switches on.
    void BuildSequencer() {
        using namespace aether::seq;
        (void)GetComponentId<Transform>();
        (void)GetComponentId<Tags>();
        const auto actor = [&](const char* tag, Vec3 at) {
            Tags tags;
            tags.names = {tag};
            const Entity e = sequence_level.CreateEntity(Transform{at, Quaternion::Identity()}, tags);
            return EnsureGuid(sequence_level, e, &sequence_guids);
        };
        const EntityGuid door = actor("Door", Vec3(0, 0, 0));
        const EntityGuid light = actor("Light", Vec3(0, 3, 0));
        LevelSequence s;
        s.name = "Intro";
        s.duration = 4.0f;
        Track slide;
        slide.id = "door";
        slide.name = "Door slide";
        slide.type = TrackType::Transform;
        slide.binding = door;
        slide.channels = {Channel{"position.x", {Key{0.0f, 0.0f, Interp::Bezier, 0, 0}, Key{2.0f, 3.0f, Interp::Linear, 0, 0}}},
                          Channel{"position.y", {}}, Channel{"position.z", {}}};
        Track marker;
        marker.id = "events";
        marker.name = "Markers";
        marker.type = TrackType::Event;
        marker.events = {EventKey{1.0f, "DoorOpening", ""}, EventKey{3.0f, "Done", ""}};
        Track lamp;
        lamp.id = "lamp";
        lamp.name = "Light";
        lamp.type = TrackType::Visibility;
        lamp.binding = light;
        lamp.channels = {Channel{"visible", {Key{0.0f, 0.0f, Interp::Constant, 0, 0}, Key{1.0f, 1.0f, Interp::Constant, 0, 0}}}};
        s.tracks = {slide, marker, lamp};
        sequence_doc = std::make_unique<SequenceDocument>(std::move(s));
        sequencer_panel = std::make_unique<SequencerPanel>(*sequence_doc, sequence_level, sequence_guids);
    }

    // A folder of sample saves to look at: a Blueprint-style save bag (with a
    // world snapshot), a settings file, and a damaged copy (bad checksum).
    // A string table to look at: English with a placeholder and a plural, French
    // complete, German with gaps; and a small content folder with UI text for
    // the gather step to find.
    void BuildLocalization() {
        std::error_code ec;
        loc_sample_dir = std::filesystem::temp_directory_path() / "aether_editor_loc_samples";
        std::filesystem::remove_all(loc_sample_dir, ec);
        std::filesystem::create_directories(loc_sample_dir / "Content" / "UI", ec);
        const std::string csv =
            "key,en,fr,de\r\n"
            "menu.play,Play,Jouer,Spielen\r\n"
            "menu.quit,Quit,Quitter,\r\n"
            "hud.coins,{count} coin{count|s},{count} pi\xC3\xA8""ce{count|s},\r\n"
            "hud.welcome,Welcome {name}!,Bienvenue {name} !,\r\n";
        const std::filesystem::path table = loc_sample_dir / "Content" / "Localization" / "strings.astrings";
        std::filesystem::create_directories(table.parent_path(), ec);
        // Sample content is best-effort; missing files are surfaced by the editor panels.
        (void)fs::WriteFileBytes(table.string(), csv.data(), csv.size());
        const std::string ui = R"({"root":{"type":"VerticalBox","children":[{"type":"Text","text":"Play","text_key":"menu.play"},{"type":"Text","text":"Settings","text_key":"menu.settings"}]}})";
        (void)fs::WriteFileBytes((loc_sample_dir / "Content" / "UI" / "menu.aui").string(), ui.data(), ui.size());
        loc_doc = std::make_unique<LocalizationDocument>();
        loc_panel = std::make_unique<LocalizationPanel>(*loc_doc);
        loc_panel->SetContentDirectory(loc_sample_dir / "Content");
        loc_panel->SetPoDirectory(loc_sample_dir / "po");
        loc_doc->Open(table);
        loc_panel->SelectLanguage("de");
        ExtensionAssetType type;
        type.name = "String Table";
        type.extension = ".astrings";
        type.open = [this](const std::filesystem::path& file) {
            if (loc_doc->Open(file)) loc_panel->SetContentDirectory(file.parent_path().parent_path());
        };
        type.owner = "editor.loc";
        extensions.AddAssetType(std::move(type));
    }

    // A small sample world to look at; the host points the debugger at the live world with SetGameplayWorld.
    void BuildGameplay() {
        using namespace aether::gas;
        aether::kit::KitRegistry gameplay_kits;
        gameplay_kits.Add(MakeGameplayKit());
        if (gameplay_kits.Resolve()) gameplay_kits.RegisterComponents();
        GameplayEffect burning;
        burning.name = "Burning";
        burning.duration_policy = GameplayEffect::Duration::Timed;
        burning.duration = 6.0f;
        burning.period = 1.0f;
        burning.modifiers = {{"Health", GameplayEffect::Op::Add, -4.0f}};
        burning.granted_tags = {GameplayTag::Make("State.Burning")};
        GameplayEffect haste;
        haste.name = "Haste";
        haste.duration_policy = GameplayEffect::Duration::Infinite;
        haste.modifiers = {{"Speed", GameplayEffect::Op::Multiply, 1.5f}};
        GameplayEffect cost;
        cost.name = "FireballCost";
        cost.modifiers = {{"Mana", GameplayEffect::Op::Add, -20.0f}};
        GameplayEffect cooldown;
        cooldown.name = "FireballCooldown";
        cooldown.duration_policy = GameplayEffect::Duration::Timed;
        cooldown.duration = 3.0f;
        cooldown.granted_tags = {GameplayTag::Make("Cooldown.Fireball")};
        for (GameplayEffect* e : {&burning, &haste, &cost, &cooldown}) gameplay_effects.Register(*e);
        GameplayAbility fireball;
        fireball.name = "Fireball";
        fireball.tags = {GameplayTag::Make("Ability.Fire")};
        fireball.cost = "FireballCost";
        fireball.cooldown = "FireballCooldown";
        gameplay_abilities.Register(fireball);
        // Systems only to set the sample up: they go away at the end of this function (and with them
        // their claim on being the active systems), leaving the components they made.
        AttributeSystem gameplay_attributes_sys(gameplay_sample);
        EffectSystem gameplay_effects_sys(gameplay_sample, gameplay_attributes_sys, gameplay_effects);
        AbilitySystem gameplay_abilities_sys(gameplay_sample, gameplay_attributes_sys, gameplay_effects_sys, gameplay_abilities, gameplay_effects);
        const Entity hero = gameplay_sample.CreateEntity(EntityName{"Sample Hero"}, Transform{Vec3(), Quaternion::Identity()});
        gameplay_attributes_sys.Define(hero, "Health", 100, 0, 100);
        gameplay_attributes_sys.Define(hero, "Mana", 50, 0, 100);
        gameplay_attributes_sys.Define(hero, "Speed", 6);
        gameplay_effects_sys.Apply(hero, "Burning");
        gameplay_effects_sys.Apply(hero, "Haste");
        gameplay_abilities_sys.Grant(hero, "Fireball");
        gameplay_abilities_sys.TryActivate(hero, "Fireball");
        gameplay_attributes_sys.ClearEvents();
        gameplay_effects_sys.ClearEvents();
        gameplay_abilities_sys.ClearEvents();
        gameplay_doc = std::make_unique<GameplayDebuggerDocument>();
        gameplay_doc->SetWorld(&gameplay_sample);
        gameplay_doc->SetLibraries(&gameplay_effects, &gameplay_abilities);
        gameplay_panel = std::make_unique<GameplayDebuggerPanel>(*gameplay_doc);
    }

    void BuildSaveInspector() {
        using namespace aether::save;
        std::error_code ec;
        save_sample_dir = std::filesystem::temp_directory_path() / "aether_editor_save_samples";
        std::filesystem::remove_all(save_sample_dir, ec);
        SaveSystem saves(save_sample_dir);
        SaveBag bag;
        bag.SetBool("tutorial_done", true);
        bag.SetInt("coins", 42);
        bag.SetFloat("health", 87.5f);
        bag.SetString("checkpoint", "Cave_2");
        bag.SetVector("respawn", Vec3(12.0f, 0.5f, -3.0f));
        SavedEntity door;
        door.guid = EntityGuid{0xD00A, 1};
        door.tag = "cave_door";
        door.components.push_back({"Door", "{\"open\":true}"});
        bag.world.entities.push_back(door);
        bag.world.destroyed.push_back(EntityGuid{0xE4E4, 2});
        bag.has_world = true;
        (void)saves.Save("slot1", bag); // a sample for the Save Inspector: a failure just leaves it empty
        (void)saves.Save("slot1", bag); // twice: the second write keeps the first as a backup
        SettingsStore<> settings(save_sample_dir);
        GameSettings s;
        s.quality = "Medium";
        s.master = 0.8f;
        settings.Set(s);
        (void)settings.Save();
        // A damaged copy: one value changed without fixing the checksum.
        std::string text;
        if (fs::ReadFileText((save_sample_dir / "slot1.asav").string(), text)) {
            const usize at = text.find("\"i\": 42");
            if (at != std::string::npos) text.replace(at + 5, 2, "99");
            std::ofstream(save_sample_dir / "damaged.asav", std::ios::binary) << text;
        }
        save_doc = std::make_unique<SaveInspectorDocument>();
        save_panel = std::make_unique<SaveInspectorPanel>(*save_doc);
        save_panel->SetDirectory(save_sample_dir);
        save_doc->Open(save_sample_dir / "slot1.asav");
        // Double-clicking a save in the Content Browser opens it here.
        for (const char* ext : {".asav", ".asettings"}) {
            ExtensionAssetType type;
            type.name = ext[1] == 'a' && ext[2] == 's' && ext[3] == 'a' ? "Save Game" : "Settings";
            type.extension = ext;
            type.open = [this](const std::filesystem::path& file) {
                save_doc->Open(file);
                save_panel->SetDirectory(file.parent_path());
            };
            type.owner = "editor.save";
            extensions.AddAssetType(std::move(type));
        }
    }

    void BuildWorld() {
        using namespace aether::terrain;
        Heightmap hm;
        hm.width = hm.height = 63;
        hm.cell_size = 1.0f;
        hm.heights.assign(63u * 63u, 0.0f);
        terrain_settings.verts_per_chunk = 32;
        terrain_settings.chunk_world_size = 31.0f;
        InitTerrainData(terrain_data, hm, terrain_settings);
        terrain_data.layers.push_back(TerrainLayer{"Grass", Vec3(0.3f, 0.6f, 0.2f), 0.0f, 0.9f, 1.0f});
        terrain_data.layers.push_back(TerrainLayer{"Rock", Vec3(0.5f, 0.5f, 0.5f), 0.0f, 0.9f, 1.0f});
        std::vector<SplatmapLayer> layers(2);
        terrain_doc =
            std::make_unique<TerrainEditDocument>(terrain_data, terrain_settings, BuildSplatmap(64, layers, {}));
        terrain_panel = std::make_unique<TerrainToolPanel>(*terrain_doc);

        foliage_layer.types.resize(1);
        foliage_doc = std::make_unique<FoliagePaintDocument>(foliage_layer);
        foliage_panel = std::make_unique<FoliagePanel>(*foliage_doc);

        scene_panel = std::make_unique<ScenePanel>();
        scene_panel->SetFileDialog(file_dialog.get());
        scene_preview = std::make_unique<ScenePreviewPanel>(*scene_panel);
        procedural_doc = std::make_unique<ProceduralWorldDocument>();
        procedural_panel = std::make_unique<ProceduralWorldPanel>(*procedural_doc, terrain_doc.get(), foliage_doc.get());

        spline_doc = std::make_unique<SplineEditDocument>();
        spline_doc->AddPoint(Vec3());
        spline_doc->AddPoint(Vec3(10, 0, 0));
        spline_doc->AddPoint(Vec3(20, 0, 8));
        spline_panel = std::make_unique<SplinePanel>(*spline_doc);

        // A level partitioned into 64 m cells, streamed around a camera at the origin.
        RegisterStreamingComponents();
        World source;
        for (int i = 0; i < 6; ++i) {
            source.CreateEntity(Transform{Vec3(10.0f + 50.0f * static_cast<f32>(i), 0, 10.0f + 25.0f * static_cast<f32>(i % 3)),
                                          Quaternion::Identity()});
        }
        streaming::PartitionSettings ps;
        ps.cell_size = 64.0f;
        partition = streaming::PartitionWorld(source, ps);
        streamed_world.CreateEntity(Transform{Vec3(0, 0, 0), Quaternion::Identity()}, StreamingSource{90.0f, true});
        streamer = std::make_unique<streaming::WorldStreamer>(
            streamed_world, partition.index, [this](const streaming::CellCoord& c, std::vector<u8>& bytes) {
                const auto it = partition.cells.find(c);
                if (it == partition.cells.end()) return false;
                bytes = it->second;
                return true;
            });
        streamer->Update();
        partition_panel = std::make_unique<WorldPartitionPanel>(*streamer, &streamed_world);
    }

    // Three crates; Net Play's Start runs them on a server with clients.
    void BuildNetworking() {
        for (int i = 0; i < 3; ++i) {
            ModelRenderer model;
            SetModelPath(model, "models/crate.gltf");
            net_level.CreateEntity(Transform{Vec3(static_cast<f32>(i) * 3.0f, 0, 5), Quaternion{}}, model);
        }
        net_session = std::make_unique<NetPlaySession>();
        net_panel = std::make_unique<NetPlayPanel>(*net_session, net_level);
        net_panel->settings.clients = 2;
        net_profiler = std::make_unique<NetProfilerPanel>(*net_session);
    }

    void BuildDebug() {
        console.CaptureLog(true);
        console_panel = std::make_unique<ConsolePanel>(console);
        profiler_panel = std::make_unique<ProfilerPanel>();
        crash_dialog = std::make_unique<CrashReporterDialog>(RecentProjects::DefaultCrashReportDir().string());
        crash_dialog->Refresh();
    }

    // A project made from a template becomes the one the Project tools work on, and the hub closes over it.
    void BuildProject() {
        new_project.on_created = [this](const std::filesystem::path& file) {
            if (OpenProject(file) && owner != nullptr) owner->project_hub_open = false;
        };
        std::string error;
        if (project_file.empty()) project_file = EditorWorkspace::SampleProject(&error);
        if (project_file.empty()) return;
        LoadProjectTools();
    }

    // Points the Project tools (and the plugins' modules) at `file`, and puts it at the front of the hub's list.
    bool OpenProject(const std::filesystem::path& file) {
        std::error_code ec;
        const bool changed = file != project_file && !std::filesystem::equivalent(file, project_file, ec);
        if (changed && HasUnsavedTilemap()) {
            const auto name = tilemap_doc->TilemapFile().filename().string();
            notifications.Post(NotificationSeverity::Warning, "Tilemap has unsaved changes",
                               "Save " + name + " in the Tilemap tool before opening another project.",
                               NotificationTarget{NotificationTarget::Kind::File, tilemap_doc->TilemapFile().string()});
            return false;
        }
        // The running build, if any, is cancelled and joined by its window's destructor.
        build_window.reset();
        sprite_atlas_panel.Clear();
        if (changed) {
            tilemap_panel.reset();
            BuildTilemap();
            tilemap_project.clear();
            project_file = file;
        }
        LoadProjectTools();
        recents.Add(project_file);
        SaveRecents();
        return true;
    }

    void SaveRecents() {
        if (!recents.Save(recents_file)) AETHER_LOG_WARN("Editor", "Couldn't save the recent-projects list to %s", recents_file.string().c_str());
    }

    void LoadProjectTools() {
        CrashHandler::SetContext("project", project_file.stem().string());
        const std::filesystem::path root = ProjectPaths::ForFile(project_file).root;
        if (!branch_injected) {
            branch = assets::QueryGitBranch(root);
            const assets::VcsStatus status = assets::QueryGitStatus(root);
            branch_synced = !status.available || status.files.empty();
        }
        std::string error;
        project_settings = std::make_unique<ProjectSettingsPanel>(project_file);
        build_window = std::make_unique<BuildPackageWindow>(project_file);
        build_window->SetSourceCheck([this]() -> std::string {
            if (project_settings && project_settings->Dirty()) return "Save or revert Project Settings before building.";
            if (tilemap_doc && tilemap_project == project_file && tilemap_doc->dirty())
                return "Save " + tilemap_doc->TilemapFile().filename().string() + " in the Tilemap tool before building.";
            if (script_project == project_file && HasUnsavedScript())
                return "Save " + script_file.filename().string() + " in the Luau Script tool before building.";
            for (std::size_t i = 0; i < document_tabs.Count(); ++i) {
                const EditorDocument& document = document_tabs.At(i);
                if (document.IsDirty())
                    return "Save or discard unsaved changes in " + document.DisplayName() + " before building.";
            }
            return {};
        });
        plugins_panel = std::make_unique<PluginsPanel>(project_file);
        content_browser = std::make_unique<ContentBrowserPanel>(project_file);
        content_browser->SetContentMovedCallback([this](const std::string& from, const std::string& to) {
            if (project_settings && project_settings->RebaseStartupScene(from, to))
                notifications.Post(NotificationSeverity::Info, "Startup scene moved", "Save Project Settings before packaging.");
        });
        project_settings->SetStartupSceneChoices([this] {
            std::vector<std::string> paths;
            if (const auto* database = content_browser ? content_browser->Database() : nullptr) {
                for (const auto* scene : database->FindByImporter("Scene"))
                    if (!scene->missing) paths.push_back(scene->path);
                std::sort(paths.begin(), paths.end());
            }
            return paths;
        });
        // Double-clicking an asset opens it in the editor that edits it (Stage 3); "Reveal in Explorer" hands the
        // path to the OS.
        content_browser->SetAssetOpener(
            [this](const std::string& path, std::string* why) { return OpenContentAsset(path, why); });
        content_browser->SetRevealer([](const std::string& path) { return RevealInOSFileManager(path); });
        build_window->SetWarningAssetActions(
            [this](const std::string& path) {
                const assets::AssetDatabase* database = content_browser ? content_browser->Database() : nullptr;
                const assets::AssetRecord* record = database ? database->FindByPath(path) : nullptr;
                return record && !record->missing && record->path == path &&
                       (record->importer == "Tilemap" || record->importer == "Tileset" || record->importer == "SpriteAtlas");
            },
            [this](const std::string& path, std::optional<BuildPackageWindow::TileWarningCell> cell, std::string* why) {
                if (!cell) return OpenContentAsset(path, why);
                const auto file = ProjectPaths::ForFile(project_file).content / path;
                const auto is_open_map = [&] {
                    return tilemap_panel && tilemap_doc && tilemap_project == project_file && tilemap_doc->TilemapFile() == file;
                };
                // These links navigate within the live map. Reopening it
                // would either clear the edit history or reject unsaved work.
                if (is_open_map()) ShowTool("Tilemap");
                else if (!OpenContentAsset(path, why)) return false;
                if (!is_open_map() || tilemap_panel->FocusCell(cell->layer, cell->x, cell->y)) return true;
                const std::string message = "The Build warning points outside the current tilemap. Rebuild to refresh warning locations.";
                if (why) *why = message;
                notifications.Post(NotificationSeverity::Warning, "Build warning location unavailable", message);
                return false;
            });
        // An asset reference in the inspector (a model's, a sky's) offers the project's assets of that kind, read from the browser's database at the time it is drawn.
        SetAssetListProvider([this](const char* asset_type) {
            std::vector<AssetChoice> choices;
            const assets::AssetDatabase* database = content_browser ? content_browser->Database() : nullptr;
            if (database == nullptr) return choices;
            for (const assets::AssetRecord* record : database->FindByImporter(asset_type)) choices.push_back({record->guid, record->path});
            std::sort(choices.begin(), choices.end(), [](const AssetChoice& a, const AssetChoice& b) { return a.name < b.name; });
            return choices;
        });
        // The Scene tool works in the project's Content folder (its open scene is left as it is), and the preview renders that project.
        if (scene_panel) {
            scene_panel->SetContentRoot(ProjectPaths::ForFile(project_file).content);
            scene_panel->SetContentIndexProvider([this] { return content_browser ? content_browser->Database() : nullptr; });
            // The Inspector header's layer dropdown offers the project's layers, live as the settings panel edits them.
            scene_panel->SetLayerNames(&project_settings->Settings().layers);
            // The toolbar's recents list is the project's, so it follows the project into Saved.
            scene_panel->SetRecentScenesFile(ProjectPaths::ForFile(project_file).saved / "recent_scenes.json");
            scene_panel->on_document_replaced = [this] { OnDocumentReplaced(); };
        }
        if (scene_preview) scene_preview->SetProject(project_file);
        // The project's plugins: their runtime and editor modules run in the editor.
        if (plugin::ResolveProjectPlugins(project_file, plugins, &error)) plugins.StartModules(true, true);
        // The project's editor scripts (Content/Editor/*.luau, §26.5).
        editor_scripts.Load(ProjectPaths::ForFile(project_file).content / "Editor");
    }

    // A new, opened or recovered scene replaces the one the recovery slot described.
    void OnDocumentReplaced() {
        autosave_elapsed = 0.0f;
        autosave_dirty_seen = scene_panel != nullptr && scene_panel->Document().IsDirty();
        // Recovery leaves the document dirty and its slot in place; a new or opened scene starts clean, and the slot
        // belonged to the scene that just went away.
        if (!autosave_dirty_seen) autosaves.Clear(project_file);
    }

    void NotifySaveFailure() {
        const std::filesystem::path& file = scene_panel->Document().FilePath();
        notifications.Post(NotificationSeverity::Error, "Save failed",
                           scene_panel->Status().empty() ? "The scene could not be saved." : scene_panel->Status(),
                           file.empty() ? NotificationTarget{}
                                        : NotificationTarget{NotificationTarget::Kind::File, file.string()});
    }

    // An open that did not happen: refused because the open scene is dirty (a warning the user can act on) or because
    // the file could not be read (an error). The path is the file that was asked for.
    void NotifyOpenFailure(const std::string& path) {
        const bool refused_for_unsaved_changes = scene_panel->Document().IsDirty();
        notifications.Post(refused_for_unsaved_changes ? NotificationSeverity::Warning : NotificationSeverity::Error,
                           refused_for_unsaved_changes ? "Unsaved changes" : "Open failed",
                           scene_panel->Status().empty() ? std::string("The scene could not be opened.") : scene_panel->Status(),
                           path.empty() ? NotificationTarget{}
                                        : NotificationTarget{NotificationTarget::Kind::File, path});
    }

    void FocusTool(const char* name) {
        for (usize i = 0; i < tools.size(); ++i) {
            if (StartsWithNoCase(tools[i].name.c_str(), name)) {
                selected = i;
                return;
            }
        }
    }

    // A toolbar action's tool: selected in the hub and popped out, so it is visible wherever the host draws.
    void ShowTool(const char* name) {
        for (usize i = 0; i < tools.size(); ++i) {
            if (StartsWithNoCase(tools[i].name.c_str(), name)) {
                selected = i;
                tools[i].window_open = true;
                return;
            }
        }
    }

    std::string SelectedSpriteAtlasPath() const {
        const auto* database = content_browser ? content_browser->Database() : nullptr;
        if (!database || !scene_panel) return {};
        const auto& document = scene_panel->Document();
        if (document.PlayState() != PlaySession::State::Editing || document.Selection().size() != 1) return {};
        const auto entity = document.Selection().front();
        const auto& world = document.GetWorld();
        const auto* sprite = world.IsAlive(entity) ? world.GetComponent<sprite2d::Sprite>(entity) : nullptr;
        if (!sprite || sprite->atlas.guid.IsNull()) return {};
        const auto* record = database->Find(sprite->atlas.guid);
        if (!record || record->missing || record->importer != "SpriteAtlas" || !HasAssetExtension(record->path, ".aatlas"))
            return {};
        return record->path;
    }

    void OpenSelectedSpriteAtlas() {
        const std::string path = SelectedSpriteAtlasPath();
        if (path.empty() || !OpenContentAsset(path, nullptr)) return;
        const auto& document = scene_panel->Document();
        const Entity entity = document.Selection().front();
        const auto* sprite = document.GetWorld().GetComponent<sprite2d::Sprite>(entity);
        const auto* animator = document.GetWorld().GetComponent<sprite2d::SpriteAnimator>(entity);
        const auto stored = [](const auto& buffer) {
            return std::string_view(buffer, std::find(buffer, buffer + sizeof(buffer), '\0') - buffer);
        };
        if (sprite) sprite_atlas_panel.FocusPreview(stored(sprite->frame), animator ? stored(animator->clip) : std::string_view{});
    }

    // Stage 3: what a double-click on an asset in the Content Browser does. One document per tool, so opening
    // another file of the same kind replaces the open one -- which a dirty document must not lose silently.
    bool OpenContentAsset(const std::string& relative, std::string* error) {
        auto fail = [&](const std::string& why) {
            if (error != nullptr) *error = why;
            notifications.Post(NotificationSeverity::Warning, "No editor", why);
            return false;
        };
        if (content_browser == nullptr) return fail("No project is open.");
        const std::filesystem::path file = ProjectPaths::ForFile(project_file).content / relative;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(file, ec)) return fail(relative + " doesn't exist.");
        std::string ext = file.extension().string();
        for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        const auto load = [&](auto& document, const char* tool, const char* kind) -> bool {
            if (document == nullptr) return fail(std::string("The ") + kind + " editor is not available.");
            if (document->Dirty())
                return fail(std::string("The ") + kind + " has unsaved changes; save it before opening " + relative + ".");
            std::string why;
            if (!document->Load(file, &why)) return fail(why.empty() ? "Couldn't open " + relative + "." : why);
            ShowTool(tool);
            return true;
        };
        if (ext == ".abp") return load(blueprint_doc, "Blueprint", "blueprint");
        if (ext == ".amat") return load(material_doc, "Material", "material");
        if (ext == ".aanim") return load(anim_doc, "Animation", "animation graph");
        if (ext == ".ablend") {
            if (!load(blend_doc, "Animation", "blend space")) return false;
            blend_editor->ResetForLoadedSpace();
            return true;
        }
        if (ext == ".acue") {
            if (!load(cue_doc, "Sound Cue", "sound cue")) return false;
            cue_editor->ResetForLoadedCue();
            return true;
        }
        if (ext == ".aui") {
            if (!load(ui_doc, "UI Designer", "UI layout")) return false;
            ui_designer->ResetForLoadedLayout();
            return true;
        }
        if (ext == ".abt") {
            if (!load(bt_doc, "Behavior Tree", "behavior tree")) return false;
            bt_editor->ResetForLoadedTree();
            return true;
        }
        if (ext == ".avfx") return load(particle_doc, "Particle System", "particle system");
        if (ext == ".aterrain") return load(terrain_doc, "Terrain", "terrain");
        if (ext == ".afoliage") return load(foliage_doc, "Foliage", "foliage");
        if (ext == ".aatlas") {
            std::string why;
            if (!sprite_atlas_panel.Open(file, content_browser->Database(), &why))
                return fail(why.empty() ? "Couldn't open " + relative + "." : why);
            ShowTool("Sprite Atlas");
            return true;
        }
        if (ext == ".atilemap" || ext == ".atileset") {
            const assets::AssetDatabase* database = content_browser->Database();
            if (database == nullptr) return fail("The asset database is not available.");
            if (ext == ".atileset") {
                // A tileset has no window of its own: it is edited with a map, so open one that uses it.
                const assets::AssetRecord* tileset = database->FindByPath(relative);
                if (tileset && tilemap_doc && tilemap_doc->dirty() &&
                    tilemap_doc->TilesetFile() == file && tilemap_doc->Map().tileset == tileset->guid) {
                    // This shared tileset is already being edited. Focus the
                    // live document rather than trying to replace its map.
                    ShowTool("Tilemap");
                    return true;
                }
                const assets::AssetRecord* map = nullptr;
                for (const assets::AssetRecord* user : tileset != nullptr ? database->Referencers(tileset->guid) : std::vector<const assets::AssetRecord*>{}) {
                    if (user->importer == "Tilemap") {
                        map = user;
                        break;
                    }
                }
                if (map == nullptr) return fail("No tilemap uses " + relative + "; a tileset is edited through the map that uses it.");
                return OpenContentAsset(map->path, error);
            }
            if (tilemap_doc == nullptr) return fail("The tilemap editor is not available.");
            // A practice map has no asset to save. Only replace it after the
            // candidate map and tileset load successfully below.
            if (tilemap_doc->dirty() && !tilemap_doc->TilemapFile().empty())
                return fail("The tilemap has unsaved changes; save it before opening " + relative + ".");
            std::string why;
            sprite2d::TilemapData map;
            if (!sprite2d::LoadTilemap(file, map, &why)) return fail(why.empty() ? "Couldn't open " + relative + "." : why);
            const assets::AssetRecord* tileset = database->Find(map.tileset);
            if (tileset == nullptr || tileset->missing) return fail(relative + " names a tileset that isn't in the project.");
            const std::filesystem::path tileset_file = ProjectPaths::ForFile(project_file).content / tileset->path;
            const bool different_map = tilemap_doc->TilemapFile() != file;
            if (!tilemap_doc->LoadDecodedMap(std::move(map), file, tileset_file, &why)) return fail(why.empty() ? "Couldn't open " + relative + "." : why);
            if (tilemap_panel) {
                if (different_map) tilemap_panel->ResetForNewMap();
                tilemap_panel->LoadTexturePreview(*database);
            }
            tilemap_project = project_file;
            ShowTool("Tilemap");
            return true;
        }
        if (ext == ".asequence") {
            if (sequence_doc == nullptr) return fail("The sequencer is not available.");
            if (sequence_doc->dirty()) return fail("The sequence has unsaved changes; save it before opening " + relative + ".");
            std::string why;
            if (!sequence_doc->Load(file, &why)) return fail(why.empty() ? "Couldn't open " + relative + "." : why);
            // The reused panel's selected key index belongs to the prior sequence.
            sequencer_panel->ClearSelection();
            ShowTool("Sequencer");
            return true;
        }
        if (ext == ".ascene" || ext == ".aesc") {
            if (scene_panel == nullptr) return fail("The scene editor is not available.");
            if (scene_panel->OpenScene(relative, false)) {
                ShowTool("Scene");
                return true;
            }
            return fail(scene_panel->Status().empty() ? "The scene could not be opened." : scene_panel->Status());
        }
        if (ext == ".luau") {
            // The sample has no file, so it is not on the quit list and cannot be saved. Only a script that was
            // opened from a file is kept until that file is saved, the same rule as a practice tilemap.
            if (HasUnsavedScript())
                return fail("The script has unsaved changes; save it before opening " + relative + ".");
            std::string text;
            if (!fs::ReadFileText(file.string(), text)) return fail("Couldn't read " + relative + ".");
            script_doc->SetText(text);
            script_file = file;
            script_project = project_file;
            script_save_error.clear();
            ShowTool("Luau Script");
            return true;
        }
        if (extensions.OpenAsset(file)) return true;
        const ExtensionAssetType* type = extensions.FindAssetTypeForPath(file);
        if (type != nullptr) return fail(type->name + " assets have no editor (" + relative + ").");
        return fail("No editor opens " + relative + ".");
    }

    // The Messages tool. A click on a target opens it the way the command palette opens an asset --
    // the Content Browser at its folder -- or selects the entity in the scene.
    void DrawMessages() {
        const NotificationTarget target = aether::editor::DrawMessagesPanel(notifications, clock);
        if (!target.IsSet()) return;
        if (target.kind == NotificationTarget::Kind::Entity) {
            EntityGuid guid;
            if (!ParseEntityGuid(target.value, guid)) return;
            SceneDocument& document = scene_panel->Document();
            const Entity entity = document.Guids().Find(document.GetWorld(), guid);
            if (entity.IsNull()) return;
            document.SetSelection({entity});
            FocusTool("Scene");
            return;
        }
        if (content_browser) {
            content_browser->OpenFolder(std::filesystem::path(target.value).parent_path().generic_string());
            FocusTool("Content Browser");
        }
    }

    bool WriteAutosave() {
        if (scene_panel == nullptr || project_file.empty()) return false;
        SceneDocument& document = scene_panel->Document();
        if (!document.IsDirty()) return false;
        std::string error;
        if (!autosaves.Write(document, project_file, document.FilePath(), &error)) {
            AETHER_LOG_WARN("Autosave", "%s", error.c_str());
            notifications.Post(NotificationSeverity::Warning, "Autosave failed",
                               error.empty() ? "The recovery copy could not be written." : error,
                               document.FilePath().empty()
                                   ? NotificationTarget{}
                                   : NotificationTarget{NotificationTarget::Kind::File, document.FilePath().string()});
            return false;
        }
        autosave_elapsed = 0.0f;
        autosave_dirty_seen = true;
        return true;
    }

    // The autosave timer: writes the open scene while it has unsaved changes, and drops the slot once they are saved.
    void TickAutosave(f32 dt) {
        if (scene_panel == nullptr) return;
        if (!scene_panel->Document().IsDirty()) {
            if (autosave_dirty_seen) {
                autosave_dirty_seen = false;
                autosaves.Clear(project_file);
            }
            autosave_elapsed = 0.0f;
            return;
        }
        autosave_dirty_seen = true;
        if (!editor_settings.autosave_enabled || project_file.empty()) return;
        autosave_elapsed += dt;
        if (autosave_elapsed < editor_settings.autosave_interval_seconds) return;
        autosave_elapsed = 0.0f; // a failed write waits another interval rather than being retried every frame
        WriteAutosave();
    }

    // A play session's runtime errors already exist as a list in the running game; this turns the first sight of each one into a
    // Messages entry carrying the entity it points at, so the list outlives the session and a click goes to the thing that failed.
    // The same error keeps counting up in the game ("repeated N times"), so the key ignores that suffix.
    void PollRuntimeErrors() {
        const bool playing = scene_panel != nullptr && scene_panel->Document().PlayState() != PlaySession::State::Editing;
        if (!playing || scene_view.shading == nullptr) {
            reported_runtime_errors.clear();
            return;
        }
        for (const SceneViewShading::RuntimeError& error : scene_view.shading->Errors()) {
            std::string key = error.text;
            if (const usize repeated = key.find(" (repeated "); repeated != std::string::npos) key.erase(repeated);
            key += '\n';
            key += error.entity_guid;
            if (!reported_runtime_errors.insert(std::move(key)).second) continue;
            NotificationTarget target;
            if (!error.entity_guid.empty()) {
                target.kind = NotificationTarget::Kind::Entity;
                target.value = error.entity_guid;
            }
            const std::string title = error.callback.empty() ? std::string("Runtime error") : "Error in " + error.callback;
            notifications.Post(NotificationSeverity::Error, title, error.text, target);
        }
    }

    // The registry's panels become tools at the end of the list (so the
    // built-in tools keep their numbers), under their own category.
    void SyncExtensions() {
        if (extensions_seen == extensions.Version()) return;
        extensions_seen = extensions.Version();
        std::vector<std::string> open;
        for (const Tool& t : tools) {
            if (t.extension && t.window_open) open.push_back(t.name);
        }
        tools.erase(std::remove_if(tools.begin(), tools.end(), [](const Tool& t) { return t.extension; }), tools.end());
        std::vector<const ExtensionPanel*> panels;
        for (const ExtensionPanel& p : extensions.Panels()) panels.push_back(&p);
        std::stable_sort(panels.begin(), panels.end(),
                         [](const ExtensionPanel* a, const ExtensionPanel* b) { return a->category < b->category; });
        for (const ExtensionPanel* p : panels) {
            Tool tool;
            tool.name = p->name;
            tool.category = p->category;
            tool.description = p->owner.empty() ? "A panel added by an extension." : "A panel added by " + p->owner + ".";
            tool.extension = true;
            tool.window_open = std::find(open.begin(), open.end(), p->name) != open.end();
            const std::string name = p->name;
            tool.draw = [this, name] {
                if (const ExtensionPanel* panel = extensions.FindPanel(name); panel && panel->draw) panel->draw();
            };
            tools.push_back(std::move(tool));
        }
        if (selected >= tools.size()) selected = 0;
    }

    void DrawProjectTool(bool settings) {
        if (!project_settings) {
            ImGui::TextDisabled("No project is open.");
            return;
        }
        if (settings) {
            project_settings->Draw();
        } else {
            build_window->Draw();
        }
    }

    void DrawCrashReports() {
        const std::string crash_dir = RecentProjects::DefaultCrashReportDir().string();
        ImGui::TextWrapped("Crash reports from earlier runs are kept in \"%s\".", crash_dir.c_str());
        if (ImGui::Button("Check for crash reports")) {
            crash_dialog->Refresh();
            crash_dialog->open = !crash_dialog->Reports().empty();
        }
        ImGui::SameLine();
        if (crash_dialog->Reports().empty()) {
            ImGui::TextDisabled("No unseen reports.");
        } else {
            ImGui::Text("%zu report(s)", crash_dialog->Reports().size());
        }
    }
};

EditorWorkspace::EditorWorkspace(std::filesystem::path project_file)
    : impl_(std::make_unique<Impl>(std::move(project_file))) {
    impl_->owner = this;
    RegisterCommands();
}

const std::filesystem::path& EditorWorkspace::ProjectFile() const { return impl_->project_file; }

bool EditorWorkspace::OpenProject(const std::filesystem::path& project_file) {
    ProjectSettings settings;
    std::string error;
    if (!LoadProject(project_file, settings, &error)) {
        impl_->notifications.Post(NotificationSeverity::Error, "Open project failed",
                                  error.empty() ? std::string("That file is not an Aether project.") : error,
                                  NotificationTarget{NotificationTarget::Kind::File, project_file.string()});
        return false;
    }
    return impl_->OpenProject(project_file);
}

void EditorWorkspace::OpenProjectHub() {
    project_hub_open = true;
    impl_->hub_status.clear();
    if (impl_->hub_path.empty()) impl_->hub_path = impl_->project_file.string();
}

const std::vector<std::filesystem::path>& EditorWorkspace::RecentProjectFiles() const { return impl_->recents.Entries(); }

void EditorWorkspace::SetRecentProjectsFile(const std::filesystem::path& file) {
    impl_->recents_file = file;
    impl_->recents = RecentProjects{};
    impl_->recents.Load(file);
}

std::size_t EditorWorkspace::RemoveMissingProjects() {
    const std::size_t removed = impl_->recents.RemoveMissing();
    if (removed != 0) impl_->SaveRecents();
    return removed;
}

std::optional<std::filesystem::path> EditorWorkspace::PickProjectFile() {
    FileDialog* picker = impl_->Picker();
    if (picker == nullptr || !picker->Available()) return std::nullopt;
    FileDialogOptions options;
    options.title = "Open project";
    options.default_extension = "aproject";
    options.filters = {{"Aether project", "aproject"}, {"All files", "*"}};
    if (!impl_->recents.Entries().empty()) options.start_path = impl_->recents.Entries().front().parent_path();
    return picker->Show(options); // an empty path means the user cancelled
}

void EditorWorkspace::SetFileDialog(FileDialog* dialog) {
    impl_->picker_override = dialog;
    if (impl_->scene_panel) impl_->scene_panel->SetFileDialog(impl_->Picker());
}

std::filesystem::path EditorWorkspace::SampleProject(std::string* error) {
    namespace stdfs = std::filesystem;
    std::error_code ec;
    const stdfs::path parent = stdfs::temp_directory_path(ec) / "aether_editor";
    const ProjectPaths paths = ProjectPaths::ForFile(parent / "SampleGame" / "SampleGame.aproject");
    if (stdfs::is_regular_file(paths.file, ec)) {
        WriteSampleEditorScript(paths.content);
        return paths.file;
    }
    stdfs::create_directories(parent, ec);
    stdfs::remove_all(paths.root, ec); // a half-made one from an earlier run
    std::string why;
    if (!CreateProject(parent, "SampleGame", nullptr, &why)) {
        if (error) *error = why;
        return {};
    }
    // A startup scene: a tagged player, a camera and a few crates.
    nlohmann::json entities = nlohmann::json::array();
    const auto add = [&](Vec3 at, const char* tag, bool camera) {
        nlohmann::json components = {{"Transform", reflect::ToJson(Transform{at, Quaternion::Identity()})}};
        Tags tags;
        tags.names = {tag};
        components["Tags"] = reflect::ToJson(tags);
        if (camera) components["Camera"] = reflect::ToJson(Camera{});
        entities.push_back({{"components", components}});
    };
    add(Vec3(0, 1, 0), "Player", false);
    add(Vec3(0, 3, 8), "MainCamera", true);
    for (int i = 0; i < 3; ++i) add(Vec3(static_cast<f32>(i) * 2.0f - 2.0f, 0.5f, -4.0f), "Crate", false);
    const nlohmann::json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", entities}};
    stdfs::create_directories(paths.content / "Scenes", ec);
    std::ofstream(paths.content / "Scenes" / "Main.ascene", std::ios::binary) << scene.dump(2);
    ProjectSettings settings;
    if (!LoadProject(paths.file, settings, &why)) {
        if (error) *error = why;
        return {};
    }
    settings.startup_scene = "Scenes/Main.ascene";
    settings.window_title = "Sample Game";
    if (!SaveProject(paths.file, settings, &why)) {
        if (error) *error = why;
        return {};
    }
    WriteSampleEditorScript(paths.content);
    return paths.file;
}
EditorWorkspace::~EditorWorkspace() {
    SetAssetListProvider(nullptr); // the provider reads this workspace's content browser
}

void EditorWorkspace::Update(f32 dt) {
    impl_->clock += static_cast<double>(dt);
    impl_->notifications.Update(impl_->clock);
    impl_->SyncExtensions();
    impl_->TickAutosave(dt);
    if (impl_->net_session->Running()) impl_->net_session->Tick(static_cast<f64>(dt));
    impl_->console.Pump();
    impl_->PollRuntimeErrors();
}

ExtensionRegistry& EditorWorkspace::Extensions() { return impl_->extensions; }
EditorScripts& EditorWorkspace::Scripts() { return impl_->editor_scripts; }

void EditorWorkspace::SetGameplayWorld(World* world, gas::AttributeSystem* attributes, gas::EffectSystem* effects, gas::AbilitySystem* abilities) {
    impl_->gameplay_source = {world, attributes, effects, abilities};
}

void EditorWorkspace::SetGameplaySourceProvider(std::function<GameplaySource()> provider) {
    impl_->gameplay_source_provider = std::move(provider);
}

usize EditorWorkspace::ToolCount() const { return impl_->tools.size(); }
const char* EditorWorkspace::ToolName(usize tool) const { return impl_->tools[tool].name.c_str(); }
const char* EditorWorkspace::ToolCategory(usize tool) const { return impl_->tools[tool].category.c_str(); }
const char* EditorWorkspace::ToolDescription(usize tool) const { return impl_->tools[tool].description.c_str(); }

i64 EditorWorkspace::FindTool(std::string_view name) const {
    if (name.empty()) return -1;
    for (usize i = 0; i < impl_->tools.size(); ++i) {
        if (StartsWithNoCase(impl_->tools[i].name.c_str(), name)) return static_cast<i64>(i);
    }
    return -1;
}

usize EditorWorkspace::Selected() const { return impl_->selected; }
void EditorWorkspace::Select(usize tool) {
    if (tool < impl_->tools.size()) impl_->selected = tool;
}
bool EditorWorkspace::IsWindowOpen(usize tool) const { return impl_->tools[tool].window_open; }
void EditorWorkspace::SetWindowOpen(usize tool, bool open) {
    if (tool < impl_->tools.size()) impl_->tools[tool].window_open = open;
}

void EditorWorkspace::DrawTool(usize tool) {
    ImGui::PushID(static_cast<int>(tool));
    impl_->tools[tool].draw();
    ImGui::PopID();
}

ScenePanel& EditorWorkspace::Scene() { return *impl_->scene_panel; }
BuildPackageWindow* EditorWorkspace::PackageWindow() { return impl_->build_window.get(); }
TilemapEditDocument& EditorWorkspace::Tilemap() { return *impl_->tilemap_doc; }

CodeDocument& EditorWorkspace::Script() { return *impl_->script_doc; }
SceneViewPanel& EditorWorkspace::SceneView() { return impl_->scene_view; }

EditorDocument& EditorWorkspace::ActiveDocument() { return *impl_->document_tabs.Active(); }
const EditorDocument& EditorWorkspace::ActiveDocument() const { return *impl_->document_tabs.Active(); }

std::size_t EditorWorkspace::DocumentCount() const { return impl_->document_tabs.Count(); }

std::size_t EditorWorkspace::ActiveDocumentIndex() const { return impl_->document_tabs.ActiveIndex(); }

EditorDocument& EditorWorkspace::DocumentAt(std::size_t index) { return impl_->document_tabs.At(index); }

const EditorDocument& EditorWorkspace::DocumentAt(std::size_t index) const { return impl_->document_tabs.At(index); }

std::size_t EditorWorkspace::OpenDocument(EditorDocument& document) {
    const std::size_t index = impl_->document_tabs.Open(document);
    ActivateDocument(index);
    return index;
}

void EditorWorkspace::ActivateDocument(std::size_t index) {
    impl_->document_tabs.Activate(index);
    if (index >= impl_->document_tabs.Count()) return;
    // A document's view is the tool that draws it; the scene's is the Scene tool, so its tab brings it back.
    if (&impl_->document_tabs.At(index) == &impl_->scene_panel->Document()) {
        const i64 scene = FindTool("Scene");
        if (scene >= 0) impl_->selected = static_cast<std::size_t>(scene);
    }
}

bool EditorWorkspace::CloseDocument(std::size_t index, bool discard) { return impl_->document_tabs.Close(index, discard); }

bool EditorWorkspace::CloseOtherDocuments(std::size_t index, bool discard) {
    return impl_->document_tabs.CloseOthers(index, discard);
}

void EditorWorkspace::RequestCloseDocument(std::size_t index) {
    if (index >= impl_->document_tabs.Count() || impl_->document_tabs.Count() == 1) return;
    EditorDocument& document = impl_->document_tabs.At(index);
    if (!document.IsDirty()) {
        impl_->document_tabs.Close(index, true);
        return;
    }
    impl_->closing_document = &document;
    impl_->close_prompt = true;
    impl_->close_error.clear();
}

bool EditorWorkspace::ClosePromptOpen() const { return impl_->close_prompt; }

bool EditorWorkspace::SaveAndCloseDocument() {
    if (!impl_->close_prompt || impl_->closing_document == nullptr) return true;
    bool saved = false;
    if (impl_->closing_document == &impl_->scene_panel->Document()) {
        saved = impl_->scene_panel->SaveScene();
        if (!saved) impl_->close_error = impl_->scene_panel->Status();
    } else {
        std::string error;
        saved = impl_->closing_document->Save({}, &error);
        if (!saved) impl_->close_error = error.empty() ? "The document could not be saved." : error;
    }
    if (!saved) return false;
    const std::optional<std::size_t> index = impl_->document_tabs.IndexOf(*impl_->closing_document);
    if (index) impl_->document_tabs.Close(*index, true);
    impl_->closing_document = nullptr;
    impl_->close_prompt = false;
    impl_->close_error.clear();
    return true;
}

void EditorWorkspace::CloseDocumentWithoutSaving() {
    if (impl_->close_prompt && impl_->closing_document != nullptr) {
        const std::optional<std::size_t> index = impl_->document_tabs.IndexOf(*impl_->closing_document);
        if (index) impl_->document_tabs.Close(*index, true);
    }
    impl_->closing_document = nullptr;
    impl_->close_prompt = false;
    impl_->close_error.clear();
}

void EditorWorkspace::CancelCloseDocument() {
    impl_->closing_document = nullptr;
    impl_->close_prompt = false;
    impl_->close_error.clear();
}

void EditorWorkspace::DrawDocumentTabs() {
    DocumentTabs& tabs = impl_->document_tabs;
    if (tabs.Empty()) {
        ImGui::TextDisabled("No document");
        return;
    }
    std::optional<std::size_t> close;
    std::optional<std::size_t> close_others;
    for (std::size_t i = 0; i < tabs.Count(); ++i) {
        EditorDocument& document = tabs.At(i);
        if (i != 0) ImGui::SameLine(0.0f, 4.0f);
        const bool active = i == tabs.ActiveIndex();
        if (active) ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        const std::string label = document.DisplayName() + "##document_tab" + std::to_string(i);
        if (ImGui::Button(label.c_str())) ActivateDocument(i);
        if (active) ImGui::PopStyleColor();
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        if (document.IsDirty()) { // the tab's dot, drawn rather than typed so it does not depend on the font atlas
            ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(max.x + 5.0f, (min.y + max.y) * 0.5f), 3.0f,
                                                        ImGui::GetColorU32(ImVec4(1.0f, 0.72f, 0.2f, 1.0f)));
        }
        if (ImGui::IsItemClicked(ImGuiMouseButton_Middle)) close = i;
        if (ImGui::BeginPopupContextItem(("##document_tab_menu" + std::to_string(i)).c_str())) {
            const bool closable = tabs.Count() > 1;
            if (ImGui::MenuItem("Close", nullptr, false, closable)) close = i;
            if (ImGui::MenuItem("Close Others", nullptr, false, closable)) close_others = i;
            ImGui::EndPopup();
        }
    }
    if (close) RequestCloseDocument(*close);
    if (close_others && !CloseOtherDocuments(*close_others)) {
        Notifications().Post(NotificationSeverity::Warning, "Documents left open",
                             "Another document has unsaved changes; save or close it first.");
    }
    DrawCloseDocumentPrompt();
}

void EditorWorkspace::DrawCloseDocumentPrompt() {
    Impl& impl = *impl_;
    if (!impl.close_prompt || impl.closing_document == nullptr) {
        impl.close_prompt_opened = false;
        return;
    }
    if (!impl.close_prompt_opened) {
        ImGui::OpenPopup("Close document?");
        impl.close_prompt_opened = true;
    }
    if (ImGui::BeginPopupModal("Close document?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::Text("Save the changes to %s before closing it?", impl.closing_document->DisplayName().c_str());
        if (ImGui::Button("Save and close")) {
            if (SaveAndCloseDocument()) ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Close without saving")) {
            CloseDocumentWithoutSaving();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            CancelCloseDocument();
            ImGui::CloseCurrentPopup();
        }
        if (!impl.close_error.empty()) ImGui::TextWrapped("%s", impl.close_error.c_str());
        ImGui::EndPopup();
    } else if (impl.close_prompt_opened) { // a host or the window manager dismissed it
        CancelCloseDocument();
    }
}

NotificationService& EditorWorkspace::Notifications() { return impl_->notifications; }
const NotificationService& EditorWorkspace::Notifications() const { return impl_->notifications; }

CommandRegistry& EditorWorkspace::Commands() { return impl_->commands; }
const CommandRegistry& EditorWorkspace::Commands() const { return impl_->commands; }

bool EditorWorkspace::RunCommand(std::string_view id) { return impl_->commands.Run(id); }

// The editor's own commands: what the File, Edit and View menus offer, and the chords the keyboard matches. A host
// adds what only it can do (the shell's layout reset) to the same table.
void EditorWorkspace::RegisterCommands() {
    const auto show_scene = [this] {
        const i64 tool = FindTool("Scene");
        if (tool >= 0) Select(static_cast<usize>(tool));
    };
    const auto document = [this]() -> SceneDocument& { return impl_->scene_panel->Document(); };
    const auto add = [this](Command command) { impl_->commands.Add(std::move(command)); };

    add({"project.open", "Open Project...", "File", false, {}, CommandScope::Global, {}, {},
         [this] {
             const std::optional<std::filesystem::path> picked = PickProjectFile();
             if (!picked) { // no platform picker: the hub names the file instead of a dialog
                 OpenProjectHub();
             } else if (!picked->empty() && OpenProject(*picked)) {
                 project_hub_open = false;
             }
         }});
    add({"project.hub", "Project Hub", "File", false, {}, CommandScope::Global, {}, {}, [this] { OpenProjectHub(); }});
    // Toolbar actions with no menu of their own; the palette lists them beside the tools they open.
    add({"project.build", "Build and Package...", "", false, {}, CommandScope::Global, {}, {},
         [this] { impl_->ShowTool("Build and Package"); }});
    add({"project.settings", "Project Settings...", "", false, {}, CommandScope::Global, {}, {},
         [this] { impl_->ShowTool("Project Settings"); }});
    add({"scene.new", "New scene", "File", true, {}, CommandScope::Global, {}, {},
         [this, show_scene] { impl_->scene_panel->NewScene(false); show_scene(); }});
    add({"scene.open", "Open scene", "File", false, {}, CommandScope::Global, {}, {},
         [this, show_scene] {
             const std::optional<std::string> picked = impl_->scene_panel->PickSceneFile(false);
             if (!picked) { // this platform has no picker: open the name in the box, as the toolbar does
                 if (!impl_->scene_panel->OpenScene(impl_->scene_panel->Path(), false))
                     impl_->NotifyOpenFailure(impl_->scene_panel->Path());
             } else if (!picked->empty()) { // the picked file is left in the box, so a refused open can be retried after saving
                 impl_->scene_panel->SetPath(*picked);
                 if (!impl_->scene_panel->OpenScene(*picked, false)) impl_->NotifyOpenFailure(*picked);
             }
             show_scene();
         }});
    add({"scene.save", "Save scene", "File", false, {ImGuiKey_S, true, false, false}, CommandScope::Scene, {}, {},
         [this, show_scene] {
             if (!impl_->scene_panel->SaveScene()) impl_->NotifySaveFailure();
             show_scene();
         }});
    add({"scene.save_as", "Save scene as", "File", false, {}, CommandScope::Global, {}, {},
         [this, show_scene] {
             const std::optional<std::string> picked = impl_->scene_panel->PickSceneFile(true);
             if (!picked) {
                 if (!impl_->scene_panel->SaveScene(impl_->scene_panel->Path())) impl_->NotifySaveFailure();
             } else if (!picked->empty()) {
                 // The picker already asked whether to replace an existing file; asking again in the panel would ask twice.
                 if (!impl_->scene_panel->SaveScene(*picked, /*overwrite=*/true)) impl_->NotifySaveFailure();
             }
             show_scene();
         }});
    add({"file.quit", "Quit", "File", true, {}, CommandScope::Global, {}, {}, [this] { RequestQuit(); }});

    add({"edit.undo", "Undo", "Edit", false, {ImGuiKey_Z, true, false, false}, CommandScope::Scene,
         [document] { return document().CanUndo(); },
         [document] {
             SceneDocument& doc = document();
             return doc.CanUndo() ? "Undo " + doc.UndoLabel() : std::string("Undo");
         },
         [document] { (void)document().Undo(); }});
    add({"edit.redo", "Redo", "Edit", false, {ImGuiKey_Y, true, false, false}, CommandScope::Scene,
         [document] { return document().CanRedo(); },
         [document] {
             SceneDocument& doc = document();
             return doc.CanRedo() ? "Redo " + doc.RedoLabel() : std::string("Redo");
         },
         [document] { (void)document().Redo(); }});
    add({"edit.duplicate", "Duplicate", "Edit", true, {ImGuiKey_D, true, false, false}, CommandScope::SceneTree,
         [document] { return !document().Selection().empty(); }, {},
         [this] { impl_->scene_panel->DuplicateSelection(); }});
    add({"edit.delete", "Delete", "Edit", false, {ImGuiKey_Delete, false, false, false}, CommandScope::SceneTree,
         [document] { return !document().Selection().empty(); }, {},
         [this] { impl_->scene_panel->DeleteSelection(); }});
    add({"edit.copy", "Copy", "Edit", true, {ImGuiKey_C, true, false, false}, CommandScope::SceneTree,
         [document] { return !document().Selection().empty(); }, {},
         [document] { document().CopySelection(); }});
    add({"edit.paste", "Paste", "Edit", false, {ImGuiKey_V, true, false, false}, CommandScope::SceneTree,
         [document] { return document().HasClipboard(); }, {},
         [document] { document().PasteClipboard(); }});
    auto rename = Command{"scene.rename", "Rename", "", false, {ImGuiKey_F2, false, false, false},
                          CommandScope::SceneTree, [document] { return !document().Selection().empty(); }, {}, {}};
    rename.run = [this] {
        const auto selection = impl_->scene_panel->Document().Selection();
        if (!selection.empty()) impl_->scene_panel->BeginRename(selection.front());
    };
    add(std::move(rename));

    // The Actor menu creates the same kinds the hierarchy's Create menu does, on the open scene (one undo step each).
    const auto create_actor = [this](const char* name, SceneEntityKind kind) {
        SceneDocument& document = impl_->scene_panel->Document();
        const Entity made = document.CreateEntity(name, kind);
        if (!made.IsNull()) document.SetSelection({made});
    };
    add({"actor.empty", "Create Empty Actor", "Actor", false, {}, CommandScope::Scene, {}, {},
         [create_actor] { create_actor("Actor", SceneEntityKind::Empty); }});
    add({"actor.camera", "Create Camera", "Actor", false, {}, CommandScope::Scene, {}, {},
         [create_actor] { create_actor("Camera", SceneEntityKind::Camera); }});
    add({"actor.cine_camera", "Create Cine Camera", "Actor", false, {}, CommandScope::Scene, {}, {},
         [create_actor] { create_actor("Cine Camera", SceneEntityKind::CineCamera); }});

    // The Asset menu: the Content Browser is where assets are made, moved and committed, so its actions focus it there.
    add({"asset.browser", "Content Browser", "Asset", false, {}, CommandScope::Global, {}, {},
         [this] { impl_->ShowTool("Content Browser"); }});
    add({"asset.open_selected_sprite_atlas", "Open selected Sprite's atlas", "Asset", false, {}, CommandScope::Global,
         [this] { return !impl_->SelectedSpriteAtlasPath().empty(); }, {},
         [this] { impl_->OpenSelectedSpriteAtlas(); }});
    add({"asset.refresh", "Refresh Assets", "Asset", true, {}, CommandScope::Global,
         [this] { return impl_->content_browser != nullptr; }, {},
         [this] {
             if (impl_->content_browser == nullptr) return;
             if (!impl_->content_browser->Refresh())
                 Notifications().Post(NotificationSeverity::Warning, "Couldn't refresh assets", impl_->content_browser->Error());
         }});
    add({"asset.validate", "Validate Assets", "Asset", false, {}, CommandScope::Global,
         [this] { return impl_->content_browser != nullptr; }, {},
         [this] {
             if (impl_->content_browser == nullptr) return;
             impl_->content_browser->validation_open = true;
             impl_->ShowTool("Content Browser");
         }});

    add({"view.command_palette", "Command Palette", "View", false, {ImGuiKey_P, true, true, false},
         CommandScope::Global, {}, {}, [this] { OpenCommandPalette(); }});
    add({"view.command_search", "Search Commands and Assets", "View", false, {ImGuiKey_K, true, false, false},
         CommandScope::Global, {}, {}, [this] { OpenCommandPalette(); }});
    add({"view.preferences", "Preferences", "View", false, {}, CommandScope::Global, {}, {},
         [this] { preferences_open = true; }});
    add({"help.shortcuts", "Keyboard Shortcuts", "Help", false, {ImGuiKey_F1, false, false, false},
         CommandScope::Global, {}, {}, [this] { shortcuts_open = true; }});
    add({"help.about", "About Aether Editor", "Help", false, {}, CommandScope::Global, {}, {},
         [this] { about_open = true; }});
}

void EditorWorkspace::DrawHelpMenu() {
    if (!ImGui::BeginMenu("Help")) return;
    DrawMenuItems("Help");
    ImGui::EndMenu();
}

void EditorWorkspace::DrawMenuItems(const char* menu) {
    for (usize i = 0; i < impl_->commands.Size(); ++i) {
        const Command& command = impl_->commands.At(i);
        if (command.menu != menu) continue;
        if (command.separator_before) ImGui::Separator();
        const std::string chord = command.chord.ToString();
        const std::string label = impl_->commands.Label(command);
        if (ImGui::MenuItem(label.c_str(), chord.empty() ? nullptr : chord.c_str(), false, impl_->commands.Enabled(command)))
            impl_->commands.Run(command.id);
    }
}

void EditorWorkspace::DrawEditMenu() {
    if (!ImGui::BeginMenu("Edit")) return;
    DrawMenuItems("Edit");
    ImGui::EndMenu();
}

void EditorWorkspace::PollShortcuts() {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput) return;
    if (ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId)) return; // a menu or a modal owns the keys
    impl_->commands.RunPressedChord(CommandScope::Global);
}

void EditorWorkspace::DrawToolsMenu() {
    impl_->extensions.PollShortcuts();
    if (ImGui::BeginMenu("Tools")) {
        const char* category = nullptr;
        bool category_open = false;
        for (usize i = 0; i < impl_->tools.size(); ++i) {
            Impl::Tool& t = impl_->tools[i];
            if (!category || std::strcmp(category, t.category.c_str()) != 0) {
                if (category_open) ImGui::EndMenu();
                category = t.category.c_str();
                category_open = ImGui::BeginMenu(category);
            }
            if (category_open && ImGui::MenuItem(t.name.c_str(), nullptr, t.window_open)) {
                t.window_open = !t.window_open;
                if (t.window_open) ImGui::SetWindowFocus(t.name.c_str());
            }
        }
        if (category_open) ImGui::EndMenu();
        // Items extensions put under "Tools/...", then the menus of their own roots.
        impl_->extensions.DrawMenuItemsOf("Tools");
        ImGui::EndMenu();
    }
    impl_->extensions.DrawMenus("Tools");
}

std::string EditorWorkspace::ActiveWorkspace() const {
    if (impl_->selected >= impl_->tools.size()) return {};
    const std::string& name = impl_->tools[impl_->selected].name;
    for (const WorkspaceEntry& workspace : kWorkspaces) {
        if (StartsWithNoCase(name.c_str(), workspace.tool)) return workspace.label;
    }
    return {};
}

bool EditorWorkspace::SelectWorkspace(std::string_view label) {
    for (const WorkspaceEntry& workspace : kWorkspaces) {
        if (label != workspace.label) continue;
        const i64 tool = FindTool(workspace.tool);
        if (tool < 0) return false;
        impl_->selected = static_cast<usize>(tool);
        return true;
    }
    return false;
}

const std::vector<EditorWorkspace::WorkspaceTab>& EditorWorkspace::WorkspaceTabs() const { return impl_->workspace_tabs; }

const EditorWorkspace::StripPlay& EditorWorkspace::WorkspaceStripPlays() const { return impl_->strip_play; }

std::string EditorWorkspace::Breadcrumb() const {
    const std::string project =
        impl_->project_file.empty() ? std::string("Untitled Project") : impl_->project_file.stem().string();
    return "Game / " + project + " / " + ActiveDocument().DisplayName();
}

// The strip the concept puts above the toolbar: the workspaces side by side, each an icon and its name, the active one
// lit with an accent underline, and Play at the right end. The panel draws and hit-tests its own tabs and chips, so the
// host window needs nothing else in it.
void EditorWorkspace::DrawWorkspaceStrip(const char* backend) {
    const std::string active = ActiveWorkspace();
    const f32 height = ImGui::GetFrameHeight();
    const f32 glyph = ImGui::GetFontSize() * 0.8f;
    const f32 pad = 8.0f;
    const f32 row_y = ImGui::GetCursorScreenPos().y;
    ImDrawList* draw = ImGui::GetWindowDrawList();
    ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(2.0f, ImGui::GetStyle().ItemSpacing.y));
    impl_->workspace_tabs.clear();
    impl_->strip_play = StripPlay{};
    for (usize i = 0; i < std::size(kWorkspaces); ++i) {
        const WorkspaceEntry& entry = kWorkspaces[i];
        const f32 text_width = ImGui::CalcTextSize(entry.label).x;
        const f32 width = pad + glyph + 6.0f + text_width + pad;
        ImGui::PushID(static_cast<int>(i));
        if (i > 0) ImGui::SameLine();
        ImGui::InvisibleButton(entry.label, ImVec2(width, height));
        const bool hovered = ImGui::IsItemHovered();
        const bool is_active = active == entry.label;
        const ImVec2 min = ImGui::GetItemRectMin();
        const ImVec2 max = ImGui::GetItemRectMax();
        const ImU32 accent = IM_COL32(91, 156, 246, 255);
        if (is_active) draw->AddRectFilled(min, max, IM_COL32(36, 48, 70, 255), 6.0f);
        else if (hovered) draw->AddRectFilled(min, max, IM_COL32(32, 36, 46, 255), 6.0f);
        if (is_active) draw->AddRectFilled(ImVec2(min.x + 8.0f, max.y - 2.0f), ImVec2(max.x - 8.0f, max.y), accent, 1.0f);
        // The icon carries the tool's category colour, faded until its workspace is active or hovered.
        ImU32 tint = CategoryColor(entry.category);
        if (!is_active && !hovered) tint = (tint & 0x00FFFFFFu) | (0x0000009Au);
        const ImVec2 centre(min.x + pad + glyph * 0.5f, (min.y + max.y) * 0.5f);
        DrawWorkspaceGlyph(draw, entry.glyph, centre, glyph, tint);
        draw->AddText(ImVec2(centre.x + glyph * 0.5f + 6.0f, min.y + (height - ImGui::GetTextLineHeight()) * 0.5f),
                      is_active || hovered ? ImGui::GetColorU32(ImGuiCol_Text) : ImGui::GetColorU32(ImGuiCol_TextDisabled), entry.label);
        if (hovered) ImGui::SetTooltip("%s  -  %s", entry.label, entry.hint);
        if (ImGui::IsItemClicked()) SelectWorkspace(entry.label);
        impl_->workspace_tabs.push_back({entry.label, entry.tool, min.x, min.y, max.x, max.y, is_active});
        ImGui::PopID();
    }
    ImGui::PopStyleVar();

    // The right end: the concept's green Play chip (with Simulate beside it while editing), Pause (or Resume), Step
    // and Stop while the game runs, then the backend. All of them are the open document's own calls, so this row cannot
    // disagree with the toolbar or the status bar about what the game is doing.
    const ImGuiStyle& style = ImGui::GetStyle();
    const f32 gap = style.ItemSpacing.x;
    const f32 content_start = ImGui::GetWindowPos().x + style.WindowPadding.x;
    const f32 content_right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - style.WindowPadding.x;
    const auto chip_width = [&style](const char* label) {
        return ImGui::CalcTextSize(label).x + style.FramePadding.x * 2.0f + 12.0f;
    };
    SceneDocument& document = impl_->scene_panel->Document();
    const PlaySession::State state = document.PlayState();
    const bool editing = state == PlaySession::State::Editing;
    const char* main_label = editing ? "Play" : (state == PlaySession::State::Playing ? "Pause" : "Resume");
    f32 group = chip_width(main_label);
    group += editing ? gap + chip_width("Simulate") : gap + chip_width("Step") + gap + chip_width("Stop");
    const f32 backend_width = backend != nullptr ? gap * 2.0f + 1.0f + gap + ImGui::CalcTextSize(backend).x : 0.0f;
    const f32 tabs_end = impl_->workspace_tabs.empty() ? content_start : impl_->workspace_tabs.back().max_x;
    const f32 start = content_right - group - backend_width;
    if (start >= tabs_end + gap * 2.0f) {
        impl_->strip_play.visible = true;
        ImGui::SetCursorScreenPos(ImVec2(start, row_y));
        const auto chip = [&](const char* label, ImU32 fill, ImU32 hover_fill, ImU32 text_color, bool enabled,
                              f32& min_x, f32& min_y, f32& max_x, f32& max_y) {
            ImGui::PushID(label);
            ImGui::InvisibleButton("##strip_chip", ImVec2(chip_width(label), height));
            const bool hovered = ImGui::IsItemHovered();
            const bool clicked = enabled && ImGui::IsItemClicked();
            const ImVec2 min = ImGui::GetItemRectMin();
            const ImVec2 max = ImGui::GetItemRectMax();
            min_x = min.x;
            min_y = min.y;
            max_x = max.x;
            max_y = max.y;
            ImGui::PopID();
            draw->AddRectFilled(min, max, enabled && hovered ? hover_fill : fill, 5.0f);
            const ImVec2 text = ImGui::CalcTextSize(label);
            draw->AddText(ImVec2((min.x + max.x - text.x) * 0.5f, (min.y + max.y - text.y) * 0.5f),
                          enabled ? text_color : IM_COL32(122, 128, 140, 255), label);
            return clicked;
        };
        const bool primary = state != PlaySession::State::Playing;
        StripPlay& laid = impl_->strip_play;
        if (chip(main_label, primary ? IM_COL32(46, 160, 67, 255) : IM_COL32(196, 132, 26, 255),
                 primary ? IM_COL32(58, 176, 82, 255) : IM_COL32(216, 148, 34, 255), IM_COL32(255, 255, 255, 255), true,
                 laid.main_min_x, laid.main_min_y, laid.main_max_x, laid.main_max_y)) {
            if (state == PlaySession::State::Playing) document.Pause();
            else document.Play();
        }
        if (ImGui::IsItemHovered()) {
            if (editing) ImGui::SetTooltip("Start the game. The camera becomes the game's camera. Stop throws away edits made while playing.");
            else if (state == PlaySession::State::Playing) ImGui::SetTooltip("Pause the game");
            else ImGui::SetTooltip("Resume the game");
        }
        if (editing) {
            ImGui::SameLine(0.0f, gap);
            if (chip("Simulate", IM_COL32(41, 47, 60, 255), IM_COL32(52, 58, 72, 255), IM_COL32(212, 217, 226, 255), true,
                     laid.simulate_min_x, laid.simulate_min_y, laid.simulate_max_x, laid.simulate_max_y))
                document.Simulate();
            ImGui::SetItemTooltip("Start the game and leave this camera where you put it. Stop throws away edits made while playing.");
        } else {
            ImGui::SameLine(0.0f, gap);
            const bool can_step = state == PlaySession::State::Paused;
            if (chip("Step", IM_COL32(41, 47, 60, 255), IM_COL32(52, 58, 72, 255), IM_COL32(212, 217, 226, 255),
                     can_step, laid.step_min_x, laid.step_min_y, laid.step_max_x, laid.step_max_y))
                document.Step();
            ImGui::SetItemTooltip("Advance the game exactly one frame while paused");
            ImGui::SameLine(0.0f, gap);
            if (chip("Stop", IM_COL32(41, 47, 60, 255), IM_COL32(52, 58, 72, 255), IM_COL32(212, 217, 226, 255),
                     true, laid.stop_min_x, laid.stop_min_y, laid.stop_max_x, laid.stop_max_y))
                document.Stop();
            ImGui::SetItemTooltip("Stop and discard the edits made while playing");
        }
        if (backend != nullptr) {
            ImGui::SameLine(0.0f, gap * 2.0f);
            ImGui::TextDisabled("|");
            ImGui::SameLine(0.0f, gap);
            ImGui::TextDisabled("%s", backend);
        }
    }
}

namespace {

// Cuts `text` on a code-point boundary so it fits `max_width`, ending in "..." when it had to.
std::string Ellipsize(const char* text, float max_width) {
    if (text == nullptr || text[0] == '\0' || max_width <= 0.0f) return {};
    if (ImGui::CalcTextSize(text).x <= max_width) return text;
    const char* ellipsis = "...";
    const float ellipsis_width = ImGui::CalcTextSize(ellipsis).x;
    std::string cut;
    const char* cursor = text;
    while (*cursor != '\0') {
        const char* next = cursor + 1;
        while ((static_cast<unsigned char>(*next) & 0xC0) == 0x80) ++next;
        std::string trial = cut;
        trial.append(cursor, next);
        if (ImGui::CalcTextSize(trial.c_str()).x + ellipsis_width > max_width) break;
        cut = std::move(trial);
        cursor = next;
    }
    return cut.empty() ? std::string(ellipsis) : cut + ellipsis;
}

} // namespace

void EditorWorkspace::DrawToolList(f32 width) {
    const std::string count = std::to_string(impl_->tools.size()) + " tools";
    ImGui::SetNextItemWidth(std::max(ImGui::GetContentRegionAvail().x - ImGui::CalcTextSize(count.c_str()).x - 12.0f, 80.0f));
    ImGui::InputTextWithHint("##tool_filter", "Search tools...", impl_->tool_filter.data(), impl_->tool_filter.size());
    ImGui::SameLine();
    ImGui::TextDisabled("%s", count.c_str());

    const f32 list_w = width > 0.0f ? width : std::max(ImGui::GetContentRegionAvail().x, 180.0f);
    if (ImGui::BeginChild("##tool_list", ImVec2(list_w, 0), ImGuiChildFlags_Borders)) {
        const char* category = nullptr;
        usize visible_tools = 0;
        for (usize i = 0; i < impl_->tools.size(); ++i) {
            const Impl::Tool& t = impl_->tools[i];
            if (!ContainsNoCase(t.name, impl_->tool_filter.data()) &&
                !ContainsNoCase(t.category, impl_->tool_filter.data()) &&
                !ContainsNoCase(t.description, impl_->tool_filter.data()))
                continue;
            ++visible_tools;
            if (!category || std::strcmp(category, t.category.c_str()) != 0) {
                category = t.category.c_str();
                ImGui::SeparatorText(category);
            }
            // One line: the badge and the name. The description is the tooltip, so a narrow column does not cut a
            // second line off mid-sentence.
            ImGui::PushID(static_cast<int>(i));
            const ImVec2 row_min = ImGui::GetCursorScreenPos();
            const f32 row_h = ImGui::GetFrameHeight();
            if (ImGui::Selectable("##row", impl_->selected == i, ImGuiSelectableFlags_None, ImVec2(0.0f, row_h))) impl_->selected = i;
            const ImVec2 row_max = ImGui::GetItemRectMax();
            if (ImGui::IsItemHovered() && !t.description.empty()) ImGui::SetTooltip("%s", t.description.c_str());
            if (ImGui::BeginPopupContextItem()) {
                if (ImGui::MenuItem("Open in its own window")) impl_->tools[i].window_open = true;
                ImGui::EndPopup();
            }
            ImDrawList* draw = ImGui::GetWindowDrawList();
            const f32 badge = ImGui::GetFontSize();
            const ImVec2 badge_at(row_min.x + 4.0f, row_min.y + (row_h - badge) * 0.5f);
            draw->AddRectFilled(badge_at, ImVec2(badge_at.x + badge, badge_at.y + badge), CategoryColor(t.category), badge * 0.5f);
            if (impl_->selected == i) {
                draw->AddRectFilled(ImVec2(row_min.x, row_min.y + 4.0f), ImVec2(row_min.x + 2.0f, row_max.y - 4.0f), IM_COL32(91, 156, 246, 255), 1.0f);
            }
            const char glyph[2] = {t.category.empty() ? '?' : t.category[0], '\0'};
            const ImVec2 glyph_size = ImGui::CalcTextSize(glyph);
            draw->AddText(ImVec2(badge_at.x + (badge - glyph_size.x) * 0.5f, badge_at.y + (badge - glyph_size.y) * 0.5f),
                          IM_COL32(255, 255, 255, 235), glyph);
            const f32 text_x = badge_at.x + badge + 6.0f;
            const float text_width = std::max(row_max.x - text_x - 8.0f, 24.0f);
            const std::string name = Ellipsize(t.name.c_str(), text_width);
            draw->AddText(ImVec2(text_x, row_min.y + (row_h - ImGui::GetTextLineHeight()) * 0.5f), ImGui::GetColorU32(ImGuiCol_Text), name.c_str());
            ImGui::PopID();
        }
        if (visible_tools == 0) ImGui::TextDisabled("No tools match this search.");
    }
    ImGui::EndChild();
}

void EditorWorkspace::DrawSelectedTool() {
    if (impl_->tools.empty()) {
        ImGui::TextDisabled("No tools.");
        return;
    }
    const usize sel = impl_->selected;
    if (ImGui::BeginChild("##tool", ImVec2(0, 0), ImGuiChildFlags_Borders)) {
        if (ImGui::SmallButton("Own window")) impl_->tools[sel].window_open = true;
        ImGui::SetItemTooltip("Move this tool into a window you can place where you want.");
        ImGui::SameLine();
        ImGui::AlignTextToFramePadding();
        ImGui::TextUnformatted(impl_->tools[sel].name.c_str());
        if (ImGui::IsItemHovered() && !impl_->tools[sel].description.empty())
            ImGui::SetTooltip("%s", impl_->tools[sel].description.c_str());
        // "Scene" in the Scene category would otherwise read as "Scene Scene".
        if (impl_->tools[sel].category != impl_->tools[sel].name) {
            ImGui::SameLine();
            ImGui::AlignTextToFramePadding();
            ImGui::TextDisabled("%s", impl_->tools[sel].category.c_str());
        }
        ImGui::Separator();
        // A popped-out tool draws in its own window, not twice.
        if (impl_->tools[sel].window_open) {
            ImGui::TextDisabled("Open in its own window.");
        } else {
            DrawTool(sel);
        }
    }
    ImGui::EndChild();
}

void EditorWorkspace::DrawHubContents() {
    DrawWorkspaceStrip();
    ImGui::Separator();
    DrawToolList(300.0f);
    ImGui::SameLine();
    DrawSelectedTool();
}

void EditorWorkspace::DrawHub(const char* title, bool* open) {
    ImGui::SetNextWindowSize(ImVec2(1100, 700), ImGuiCond_FirstUseEver);
    if (ImGui::Begin(title, open)) DrawHubContents();
    ImGui::End();
}

void EditorWorkspace::DrawWindows() {
    PollShortcuts(); // inside a frame, where ImGui's input is valid
    int cascade = 0;
    for (usize i = 0; i < impl_->tools.size(); ++i) {
        Impl::Tool& t = impl_->tools[i];
        if (!t.window_open) continue;
        const f32 offset = 30.0f * static_cast<f32>(cascade++ % 8);
        ImGui::SetNextWindowPos(ImVec2(120.0f + offset, 80.0f + offset), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowSize(ImVec2(900, 600), ImGuiCond_FirstUseEver);
        if (ImGui::Begin(t.name.c_str(), &t.window_open)) DrawTool(i);
        ImGui::End();
    }
    impl_->crash_dialog->Draw();
    DrawCommandPalette();
    DrawDataSafetyWindows();
    if (project_hub_open) DrawProjectHub();
    if (shortcuts_open) DrawShortcutCheatSheet();
    if (about_open) DrawAbout();
    // Toasts last, so they sit above a modal. Clicking one is the way to the Messages list, where
    // the target links are; the toast itself only says what happened.
    if (DrawNotificationToasts(impl_->notifications) != 0) {
        impl_->notifications.MarkAllRead();
        const i64 messages = FindTool("Messages");
        if (messages >= 0) {
            Select(static_cast<usize>(messages));
            impl_->tools[static_cast<usize>(messages)].window_open = true;
        }
    }
}

// The main toolbar: every action is a command or a document call, so it cannot disagree with the menus, the palette or
// the keyboard about what is enabled or what a chord is. The transform controls are the Scene View's own tools, so a
// keyboard W/E/R/Q and these buttons are the same state.
void EditorWorkspace::DrawMainToolbar() {
    Impl& impl = *impl_;
    SceneDocument& document = impl.scene_panel->Document();
    int id = 0; // stable ids for the tooltips: the toolbar draws the same labels every frame
    const auto command_button = [this, &id](const char* command_id, const char* label) {
        const Command* command = impl_->commands.Find(command_id);
        const bool enabled = command != nullptr && impl_->commands.Enabled(*command);
        ImGui::PushID(id++);
        ImGui::BeginDisabled(!enabled);
        const bool clicked = ImGui::Button(label);
        ImGui::EndDisabled();
        if (command != nullptr) {
            const std::string chord = command->chord.ToString();
            const std::string what = impl_->commands.Label(*command);
            ImGui::SetItemTooltip("%s%s%s%s", what.c_str(), chord.empty() ? "" : "  (", chord.c_str(),
                                  chord.empty() ? "" : ")");
        }
        ImGui::PopID();
        return clicked;
    };

    if (command_button("scene.save", "Save")) impl_->commands.Run("scene.save");
    ImGui::SameLine();
    if (command_button("edit.undo", "Undo")) impl_->commands.Run("edit.undo");
    ImGui::SameLine();
    if (command_button("edit.redo", "Redo")) impl_->commands.Run("edit.redo");
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    // The concept's row 3: the gizmo's icons first, then the view's "Perspective", "Lit" and "Show" dropdowns, then the
    // space, pivot and snap controls. The view's own toolbar row draws the same parts in the same order.
    impl.scene_view.Tools().DrawModeIcons();
    ImGui::SameLine();
    impl.scene_view.DrawLookToolbar();
    ImGui::SameLine();
    impl.scene_view.Tools().DrawSpaceAndSnap();
    ImGui::SameLine();
    ImGui::TextDisabled("|");
    ImGui::SameLine();
    if (command_button("project.build", "Build")) impl_->commands.Run("project.build");
    ImGui::SameLine();
    if (command_button("view.preferences", "Settings")) impl_->commands.Run("view.preferences");

    // The concept's right end: where in the project the open scene sits, and a dot that is green once it is saved and
    // amber while it is not. Text, not a button -- Save above is the action.
    const std::string crumb = Breadcrumb();
    const std::string saved = document.IsDirty() ? "Unsaved changes" : "World saved";
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImGuiStyle& style = ImGui::GetStyle();
    const f32 right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - style.WindowPadding.x;
    const f32 crumb_w = ImGui::CalcTextSize(crumb.c_str()).x;
    const f32 saved_w = ImGui::CalcTextSize(saved.c_str()).x;
    const f32 dot_gap = 18.0f;
    const f32 left = right - crumb_w - saved_w - dot_gap;
    if (left > ImGui::GetItemRectMax().x + 16.0f) {
        const f32 y = ImGui::GetWindowPos().y + (ImGui::GetWindowHeight() - ImGui::GetTextLineHeight()) * 0.5f;
        draw->AddText(ImVec2(left, y), ImGui::GetColorU32(ImGuiCol_TextDisabled), crumb.c_str());
        const ImVec2 dot(right - saved_w - dot_gap * 0.5f, y + ImGui::GetTextLineHeight() * 0.5f);
        draw->AddCircleFilled(dot, 3.0f, document.IsDirty() ? IM_COL32(255, 184, 51, 255) : IM_COL32(88, 196, 118, 255));
        draw->AddText(ImVec2(right - saved_w, y), ImGui::GetColorU32(ImGuiCol_TextDisabled), saved.c_str());
    }
}

namespace {

const char* PlayStateName(PlaySession::State state, bool simulating) {
    switch (state) {
    case PlaySession::State::Playing: return simulating ? "Simulating" : "Playing";
    case PlaySession::State::Paused: return simulating ? "Simulating (paused)" : "Paused";
    default: return "Editing";
    }
}

// The OS half of the platform segment ("Windows · Vulkan"); the backend half is the host's.
const char* HostOSName() {
#if defined(_WIN32)
    return "Windows";
#elif defined(__APPLE__)
    return "macOS";
#else
    return "Linux";
#endif
}

} // namespace

EditorWorkspace::StatusBarInfo EditorWorkspace::StatusBar() {
    StatusBarInfo info;
    info.status = "Ready";
    if (!impl_->backend_label.empty()) info.platform = std::string(HostOSName()) + " \xC2\xB7 " + impl_->backend_label;
    info.project = impl_->project_file.empty() ? "No project" : impl_->project_file.stem().string();
    const EditorDocument& document = ActiveDocument();
    info.document = document.DisplayName();
    info.dirty = document.IsDirty();
    info.play = PlayStateName(Scene().Document().PlayState(), Scene().Document().IsSimulating());
    info.selected = Scene().Document().Selection().size();
    info.entities = Scene().Document().Entities().size();
    info.branch = impl_->branch;
    info.synced = impl_->branch_synced;
    if (impl_->build_window != nullptr) {
        PackageRunner& runner = *impl_->build_window;
        if (runner.Busy()) {
            const std::string stage = runner.Stage();
            const int percent = static_cast<int>(runner.Progress() * 100.0f + 0.5f);
            info.job = (stage.empty() ? std::string("Building") : stage) + " " + std::to_string(percent) + "%";
            info.status = info.job;
            info.status_ok = false;
        } else if (runner.Game().Running()) {
            info.job = "Game running";
            info.status = info.job;
            info.status_ok = false;
        } else if (runner.LastResult() == PackageRunner::Result::Succeeded) {
            info.status = "Build succeeded";
        } else if (runner.LastResult() == PackageRunner::Result::Failed) {
            info.status = "Build failed";
            info.status_ok = false;
        }
    }
    info.unread = impl_->notifications.UnreadCount();
    return info;
}

const EditorWorkspace::StatusBarRects& EditorWorkspace::LastStatusBarRects() const { return impl_->status_rects; }

void EditorWorkspace::SetBackendLabel(std::string label) {
    if (impl_->backend_label == label) return;
    impl_->backend_label = std::move(label);
}

void EditorWorkspace::SetSourceControlSynced(bool synced) { impl_->branch_synced = synced; }

void EditorWorkspace::DrawStatusBar() {
    const StatusBarInfo info = StatusBar();
    impl_->status_rects = StatusBarRects{};
    const auto separator = [] {
        ImGui::SameLine(0.0f, 8.0f);
        ImGui::TextDisabled("\xC2\xB7");
        ImGui::SameLine(0.0f, 8.0f);
    };
    // A small filled dot before a label, as the concept leads its build state and trails its session state.
    const auto dot = [](const ImVec4& color) {
        const ImVec2 cursor = ImGui::GetCursorScreenPos();
        const f32 height = ImGui::GetTextLineHeight();
        ImGui::Dummy(ImVec2(8.0f, height));
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(cursor.x + 4.0f, cursor.y + height * 0.5f), 3.0f,
                                                    ImGui::GetColorU32(color));
        ImGui::SameLine(0.0f, 4.0f);
    };
    const ImVec4 green(0.35f, 0.77f, 0.46f, 1.0f);
    const ImVec4 amber(1.0f, 0.72f, 0.2f, 1.0f);

    dot(info.status_ok ? green : amber);
    ImGui::TextUnformatted(info.status.c_str());
    if (!info.status_ok) ImGui::SetItemTooltip("%s", info.job.empty() ? "The last build failed" : info.job.c_str());

    if (!info.platform.empty()) {
        separator();
        ImGui::TextDisabled("%s", info.platform.c_str());
        ImGui::SetItemTooltip("The OS and renderer the editor is running on");
    }

    separator();
    ImGui::TextUnformatted(info.project.c_str());
    if (!impl_->project_file.empty()) ImGui::SetItemTooltip("%s", impl_->project_file.string().c_str());

    separator();
    ImGui::Text("%s%s", info.document.c_str(), info.dirty ? " *" : "");
    if (info.dirty) ImGui::SetItemTooltip("Unsaved changes");

    if (!info.branch.empty()) {
        separator();
        ImGui::Text("%s \xC2\xB7 %s", info.branch.c_str(), info.synced ? "synced" : "unsaved changes");
        ImGui::SetItemTooltip(info.synced ? "The working tree has no uncommitted changes" : "The working tree has uncommitted changes");
    }

    separator();
    ImGui::Text(info.entities == 1 ? "%zu entity" : "%zu entities", info.entities);
    ImGui::SetItemTooltip("Entities in the open scene");

    if (info.selected > 0) {
        separator();
        ImGui::Text("%zu selected", info.selected);
        ImGui::SetItemTooltip("Entities selected in the scene");
    }

    separator();
    if (std::string(info.play) == "Editing") {
        ImGui::TextDisabled("%s", info.play);
    } else {
        ImGui::TextColored(amber, "%s", info.play);
    }

    const f32 framerate = ImGui::GetIO().Framerate;
    if (framerate > 0.5f) {
        separator();
        ImGui::TextDisabled("CPU %.1f ms", 1000.0f / framerate);
        ImGui::SetItemTooltip("The frame the editor just drew (%.0f fps)", framerate);
    }

    separator();
    const std::string label = info.unread > 0 ? "Messages (" + std::to_string(info.unread) + ")" : std::string("Messages");
    if (ImGui::SmallButton(label.c_str())) {
        const i64 messages = FindTool("Messages");
        if (messages >= 0) {
            Select(static_cast<usize>(messages));
            SetWindowOpen(static_cast<usize>(messages), true);
            impl_->notifications.MarkAllRead();
        }
    }
    ImGui::SetItemTooltip("%s", info.unread > 0 ? "Unread messages: click to open the list" : "Open the message list");

    // The concept's far end: a green dot and "Local session ready". Drawn, not laid out, so the host's cursor stays
    // where the left segments ended.
    const char* session = "Local session ready";
    const f32 text_width = ImGui::CalcTextSize(session).x;
    const f32 right = ImGui::GetWindowPos().x + ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - 4.0f;
    const f32 left = right - text_width - 14.0f;
    if (left > ImGui::GetItemRectMax().x + 24.0f) {
        const f32 y = ImGui::GetWindowPos().y + (ImGui::GetWindowHeight() - ImGui::GetTextLineHeight()) * 0.5f;
        ImGui::GetWindowDrawList()->AddCircleFilled(ImVec2(left + 4.0f, y + ImGui::GetTextLineHeight() * 0.5f), 3.0f,
                                                    ImGui::GetColorU32(green));
        ImGui::GetWindowDrawList()->AddText(ImVec2(left + 14.0f, y), ImGui::GetColorU32(ImGuiCol_TextDisabled), session);
        impl_->status_rects.local_visible = true;
        impl_->status_rects.local_min_x = left;
        impl_->status_rects.local_min_y = y;
        impl_->status_rects.local_max_x = right;
        impl_->status_rects.local_max_y = y + ImGui::GetTextLineHeight();
    }
}

void EditorWorkspace::RefreshSourceControl() {
    if (impl_->branch_injected || impl_->project_file.empty()) return;
    const std::filesystem::path root = ProjectPaths::ForFile(impl_->project_file).root;
    impl_->branch = assets::QueryGitBranch(root);
    const assets::VcsStatus status = assets::QueryGitStatus(root);
    impl_->branch_synced = !status.available || status.files.empty();
}

void EditorWorkspace::SetSourceControlBranch(std::string branch) {
    impl_->branch_injected = true;
    impl_->branch = std::move(branch);
}

void EditorWorkspace::OpenCommandPalette() {
    command_palette_open = true;
    impl_->palette_focus = true;
}

const std::string& EditorWorkspace::PaletteQuery() const { return impl_->palette_query; }

const EditorWorkspace::CommandSearchBox& EditorWorkspace::LastCommandSearch() const { return impl_->command_search; }

// The concept's "Search commands, assets... Ctrl K" at the menu bar's right end: the box is the palette's query, so
// typing here and typing in the palette are one text, and the palette opens on the first click or character. Ctrl+K
// focuses the palette's own box instead: the menu bar's is in the menu nav layer, which SetKeyboardFocusHere does not
// reach, and the two boxes edit the same string either way.
void EditorWorkspace::DrawCommandSearch(f32 width) {
    impl_->command_search = CommandSearchBox{};
    ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, 5.0f);
    ImGui::SetNextItemWidth(width);
    const bool submitted = ImGui::InputTextWithHint("##command_search", "Search commands, assets...  Ctrl K",
                                                    &impl_->palette_query, ImGuiInputTextFlags_EnterReturnsTrue);
    if (submitted) impl_->palette_submit = true;
    if (ImGui::IsItemActivated() || ImGui::IsItemEdited() || submitted) command_palette_open = true;
    if (ImGui::IsItemHovered() && !ImGui::IsItemActive()) ImGui::SetTooltip("Search the tools, commands and assets (Ctrl+K)");
    impl_->command_search.visible = true;
    impl_->command_search.min_x = ImGui::GetItemRectMin().x;
    impl_->command_search.min_y = ImGui::GetItemRectMin().y;
    impl_->command_search.max_x = ImGui::GetItemRectMax().x;
    impl_->command_search.max_y = ImGui::GetItemRectMax().y;
    ImGui::PopStyleVar();
}

// "Ironvale · All changes saved", in the active document's words: the chip beside the mark and the breadcrumb read the
// same flag, so the two cannot disagree about whether anything is unsaved.
std::string EditorWorkspace::ProjectChipLabel() const {
    const std::string project =
        impl_->project_file.empty() ? std::string("Untitled Project") : impl_->project_file.stem().string();
    return project + (ActiveDocument().IsDirty() ? " · Unsaved changes" : " · All changes saved");
}

const EditorWorkspace::MenuChip& EditorWorkspace::LastProjectChip() const { return impl_->project_chip; }

const EditorWorkspace::MenuChip& EditorWorkspace::LastAvatar() const { return impl_->avatar; }

// The concept's chip: the project's name in the bar's text colour, a dot that turns amber while the scene has changes,
// and the state in the muted colour. Drawn onto an invisible button so it has a rectangle without pretending to be a
// button -- a click on it does nothing, as in the concept.
void EditorWorkspace::DrawProjectChip() {
    impl_->project_chip = MenuChip{};
    const std::string project =
        impl_->project_file.empty() ? std::string("Untitled Project") : impl_->project_file.stem().string();
    const char* state = ActiveDocument().IsDirty() ? "Unsaved changes" : "All changes saved";
    const f32 pad = 8.0f;
    const f32 gap = 7.0f;
    const ImVec2 project_size = ImGui::CalcTextSize(project.c_str());
    const ImVec2 state_size = ImGui::CalcTextSize(state);
    const f32 width = pad * 2.0f + project_size.x + gap * 2.0f + 5.0f + state_size.x;
    ImGui::InvisibleButton("##project_chip", ImVec2(width, ImGui::GetFrameHeight()));
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    const f32 y = std::floor(min.y + (max.y - min.y - project_size.y) * 0.5f);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddText(ImVec2(min.x + pad, y), ImGui::GetColorU32(ImGuiCol_Text), project.c_str());
    const ImVec2 dot(min.x + pad + project_size.x + gap, y + project_size.y * 0.5f);
    draw->AddCircleFilled(dot, 3.0f, ActiveDocument().IsDirty() ? IM_COL32(255, 184, 51, 255) : IM_COL32(88, 196, 118, 255));
    draw->AddText(ImVec2(dot.x + gap, y), ImGui::GetColorU32(ImGuiCol_TextDisabled), state);
    ImGui::SetItemTooltip("The project the editor is working on, and whether its scene is saved");
    impl_->project_chip.visible = true;
    impl_->project_chip.min_x = min.x;
    impl_->project_chip.min_y = min.y;
    impl_->project_chip.max_x = max.x;
    impl_->project_chip.max_y = max.y;
}

// The OS user's first letters: "Ada Lovelace" gives AL, "ada" gives AD, and a name with none gives the editor's own.
std::string EditorWorkspace::UserInitials() const {
    if (!impl_->user_initials.empty()) return impl_->user_initials;
    for (const char* key : {"USERNAME", "USER", "LOGNAME"}) {
        const char* name = std::getenv(key);
        if (name == nullptr || *name == '\0') continue;
        std::vector<std::string> words(1);
        for (const char c : std::string(name)) {
            const bool separator = c == '.' || c == '-' || c == '_' || std::isspace(static_cast<unsigned char>(c)) != 0;
            if (separator) {
                if (!words.back().empty()) words.emplace_back();
            } else {
                words.back().push_back(c);
            }
        }
        std::string initials;
        for (const std::string& word : words) {
            if (word.empty() || initials.size() >= 2) continue;
            const usize take = words.size() == 2 ? 1 : 2; // one name gives its first two letters, two give one each
            for (usize i = 0; i < take && i < word.size() && initials.size() < 2; ++i)
                initials.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(word[i]))));
        }
        if (!initials.empty()) return initials;
    }
    return "AE";
}

void EditorWorkspace::SetUserInitials(std::string initials) {
    for (char& c : initials) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    impl_->user_initials = std::move(initials);
}

// The concept's avatar at the bar's right end: a quiet slate circle with the initials, after the search box.
void EditorWorkspace::DrawUserAvatar() {
    impl_->avatar = MenuChip{};
    const std::string initials = UserInitials();
    const f32 size = ImGui::GetFrameHeight();
    ImGui::InvisibleButton("##user_avatar", ImVec2(size, size));
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    const ImVec2 center((min.x + max.x) * 0.5f, (min.y + max.y) * 0.5f);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    draw->AddCircleFilled(center, size * 0.46f, IM_COL32(74, 88, 112, 255));
    ImGui::PushFont(ImGui::GetFont(), ImGui::GetFontSize() * 0.72f);
    const ImVec2 text = ImGui::CalcTextSize(initials.c_str());
    draw->AddText(ImVec2(std::floor(center.x - text.x * 0.5f), std::floor(center.y - text.y * 0.5f)), IM_COL32(235, 240, 248, 255),
                  initials.c_str());
    ImGui::PopFont();
    ImGui::SetItemTooltip("Local session as %s", initials.c_str());
    impl_->avatar.visible = true;
    impl_->avatar.min_x = min.x;
    impl_->avatar.min_y = min.y;
    impl_->avatar.max_x = max.x;
    impl_->avatar.max_y = max.y;
}

void EditorWorkspace::DrawCommandPalette() {
    const bool menu_submit = impl_->palette_submit;
    impl_->palette_submit = false;
    if (!command_palette_open) {
        impl_->palette_query.clear(); // the menu bar's box shows nothing while the palette is closed
        impl_->palette_focus = false;
        return;
    }
    bool open = command_palette_open;
    ImGui::SetNextWindowSize(ImVec2(520, 360), ImGuiCond_FirstUseEver);
    // NoFocusOnAppearing: the palette usually appears because the menu bar's search box was clicked or Ctrl+K was
    // pressed, and a window taking focus as it appears would take the keyboard away from that box (ImGui clears the
    // active input when another window is focused), so the first characters typed would go nowhere.
    const bool visible = ImGui::Begin("Command Palette", &open, ImGuiWindowFlags_NoFocusOnAppearing);
    if (!visible && !menu_submit) {
        ImGui::End();
        command_palette_open = open;
        return;
    }

    bool submitted = menu_submit;
    if (visible) {
        ImGui::SetNextItemWidth(-1.0f);
        if (impl_->palette_focus) {
            ImGui::SetKeyboardFocusHere();
            impl_->palette_focus = false;
        }
        if (ImGui::InputTextWithHint("##palette_query", "Search tools", &impl_->palette_query,
                                     ImGuiInputTextFlags_EnterReturnsTrue)) submitted = true;
    }

    // Search only once, after any input update. The menu bar can submit even when the palette body is not visible.
    const assets::AssetDatabase* palette_assets = impl_->asset_database;
    ContentBrowserPanel* browser = impl_->content_browser.get();
    if (browser != nullptr && palette_assets == nullptr) palette_assets = browser->Database();
    CommandPalette palette(*this, palette_assets, impl_->palette_query);
    if (browser != nullptr) {
        // Use the live browser to focus the chosen asset's folder.
        palette.SetAssetOpener([browser](const std::string& path) {
            browser->OpenFolder(std::filesystem::path(path).parent_path().generic_string());
        });
    } else {
        palette.SetAssetOpener(impl_->asset_opener);
    }
    if (submitted && palette.ActivateFirst(*this)) open = false;
    if (visible) {
        for (std::size_t i = 0; i < palette.Results().size(); ++i) {
            const PaletteEntry& entry = palette.Results()[i];
            std::string label;
            std::string chord;
            bool enabled = true;
            if (entry.kind == PaletteKind::Tool) {
                label = ToolName(entry.tool);
            } else if (entry.kind == PaletteKind::Command) {
                const Command* command = impl_->commands.Find(entry.command);
                label = command != nullptr ? impl_->commands.Label(*command) : entry.command;
                enabled = command != nullptr && impl_->commands.Enabled(*command);
                if (command != nullptr) chord = command->chord.ToString();
            } else {
                label = entry.path;
            }
            ImGui::PushID(static_cast<int>(i));
            ImGui::BeginDisabled(!enabled);
            if (ImGui::Selectable(label.c_str()) && palette.Activate(*this, i)) open = false;
            ImGui::EndDisabled();
            if (!chord.empty()) {
                ImGui::SameLine();
                ImGui::TextDisabled("%s", chord.c_str());
            }
            ImGui::PopID();
        }
        if (palette.Results().empty()) ImGui::TextDisabled("No matching tools or commands.");
    }
    ImGui::End();
    command_palette_open = open;
}

void EditorWorkspace::SetAssetDatabase(const assets::AssetDatabase* database) { impl_->asset_database = database; }

void EditorWorkspace::SetAssetOpener(std::function<void(const std::string&)> opener) {
    impl_->asset_opener = std::move(opener);
}

bool EditorWorkspace::ImportDroppedFiles(const std::vector<std::string>& files, std::string* error) {
    ContentBrowserPanel* browser = impl_->content_browser.get();
    if (browser == nullptr) {
        if (error != nullptr) *error = "No project is open.";
        return false;
    }
    usize imported = 0;
    std::string refusal;
    if (!browser->ImportFiles(files, &imported, &refusal)) {
        impl_->notifications.Post(NotificationSeverity::Error, "Import failed", refusal);
        if (error != nullptr) *error = refusal;
        return false;
    }
    const std::string where = browser->Folder().empty() ? std::string("Content") : "Content/" + browser->Folder();
    if (imported == 0) {
        impl_->notifications.Post(NotificationSeverity::Info, "Nothing to import",
                                  "The dropped files are already in " + where + ".");
    } else {
        impl_->notifications.Post(NotificationSeverity::Success, "Imported",
                                  std::to_string(imported) + " file" + (imported == 1 ? "" : "s") + " into " + where + ".");
    }
    impl_->ShowTool("Content Browser");
    return true;
}

bool EditorWorkspace::OpenAsset(const std::string& path, std::string* error) {
    if (error != nullptr) error->clear();
    return impl_->OpenContentAsset(path, error);
}

EditorSettings& EditorWorkspace::Settings() { return impl_->editor_settings; }

bool EditorWorkspace::SaveSettings() { return impl_->editor_settings.Save(EditorSettings::DefaultFile()); }

std::vector<EditorWorkspace::Impl::QuitChoice> EditorWorkspace::Impl::FindUnsaved() const {
    std::vector<QuitChoice> choices;
    Impl* self = const_cast<Impl*>(this);
    const auto add = [&](const char* kind, std::string label, std::function<bool(std::string*)> commit) {
        choices.push_back(QuitChoice{kind, std::move(label), true, std::move(commit)});
    };
    if (scene_panel != nullptr) {
        for (std::size_t i = 0; i < document_tabs.Count(); ++i) {
            EditorDocument* document = &document_tabs.At(i);
            if (!document->IsDirty()) continue;
            const std::string label = document->FilePath().empty() ? std::string("Untitled") : document->DisplayName();
            const bool scene = document == &scene_panel->Document();
            add(document->Kind(), label, [self, document, scene](std::string* error) {
                if (scene) {
                    if (self->scene_panel->SaveScene()) return true;
                    if (error != nullptr)
                        *error = self->scene_panel->Status().empty() ? std::string("The scene could not be saved.")
                                                                    : self->scene_panel->Status();
                    self->NotifySaveFailure();
                    return false;
                }
                return document->Save({}, error);
            });
        }
    }
    if (HasUnsavedTilemap()) {
        add("tilemap", tilemap_doc->TilemapFile().filename().string(), [doc = tilemap_doc.get()](std::string* error) {
            return doc->Save(error);
        });
    }
    const auto file_doc = [&](const char* kind, auto& doc) {
        if (!doc || !doc->Dirty() || doc->Path().empty()) return;
        add(kind, doc->Path().filename().string(), [raw = doc.get()](std::string* error) { return raw->Save(error); });
    };
    file_doc("blueprint", blueprint_doc);
    file_doc("material", material_doc);
    file_doc("particle system", particle_doc);
    file_doc("animation", anim_doc);
    file_doc("blend space", blend_doc);
    file_doc("sound cue", cue_doc);
    file_doc("UI layout", ui_doc);
    file_doc("behavior tree", bt_doc);
    file_doc("terrain", terrain_doc);
    file_doc("foliage", foliage_doc);
    file_doc("sequence", sequence_doc);
    if (loc_doc && loc_doc->Dirty() && loc_doc->IsOpen()) {
        add("string table", loc_doc->File().filename().string(), [doc = loc_doc.get()](std::string* error) {
            if (doc->Save()) return true;
            if (error != nullptr)
                *error = doc->Errors().empty() ? std::string("The string table could not be saved.") : doc->Errors().front();
            return false;
        });
    }
    if (HasUnsavedScript()) {
        add("script", script_file.filename().string(), [self](std::string* error) { return self->SaveScript(error); });
    }
    if (project_settings && project_settings->Dirty() && !project_file.empty()) {
        add("project settings", project_file.filename().string(), [self](std::string* error) {
            return self->project_settings->Save(error);
        });
    }
    return choices;
}

bool EditorWorkspace::HasUnsavedChanges() const { return !impl_->FindUnsaved().empty(); }

bool EditorWorkspace::HasRecoverableAutosave() const {
    return impl_->autosaves.Find(impl_->project_file).IsValid();
}

bool EditorWorkspace::AutosaveNow() { return impl_->WriteAutosave(); }

bool EditorWorkspace::RecoverAutosave() {
    const SceneAutosaveSlot slot = impl_->autosaves.Find(impl_->project_file);
    if (!slot.IsValid()) return false;
    if (!impl_->scene_panel->LoadRecovered(slot.scene, slot.source)) {
        impl_->notifications.Post(NotificationSeverity::Error, "Recovery failed",
                                  impl_->scene_panel->Status().empty() ? "The autosave could not be read."
                                                                       : impl_->scene_panel->Status());
        return false;
    }
    impl_->autosave_elapsed = 0.0f;
    impl_->autosave_dirty_seen = true;
    impl_->notifications.Post(
        NotificationSeverity::Success, "Recovered unsaved work",
        (slot.source.empty() ? std::string("The autosave of a never-saved scene is open")
                             : "The autosave of " + slot.source.string() + " is open") +
            " and has not been saved.",
        slot.source.empty() ? NotificationTarget{}
                            : NotificationTarget{NotificationTarget::Kind::File, slot.source.string()});
    return true;
}

void EditorWorkspace::DiscardAutosave() {
    const bool had_slot = impl_->autosaves.Find(impl_->project_file).IsValid();
    impl_->autosaves.Clear(impl_->project_file);
    if (had_slot) {
        impl_->notifications.Post(NotificationSeverity::Info, "Autosave discarded",
                                  "The recovery copy was removed; the scene file is unchanged.");
    }
}

void EditorWorkspace::OfferRecovery() {
    if (impl_->recovery_offered) return;
    impl_->recovery_offered = true;
    const SceneAutosaveSlot slot = impl_->autosaves.Find(impl_->project_file);
    if (!slot.IsValid()) return;
    if (impl_->scene_panel != nullptr && ActiveDocument().IsDirty()) return; // the open scene's own prompt comes first; nothing is thrown away without an answer
    impl_->recovery_slot = slot;
    impl_->recovery_prompt = true;
}

void EditorWorkspace::RequestQuit() {
    impl_->quit_choices = impl_->FindUnsaved();
    if (impl_->quit_choices.empty()) {
        if (on_quit_confirmed) on_quit_confirmed();
        return;
    }
    impl_->quit_error.clear();
    impl_->quit_prompt = true;
}

bool EditorWorkspace::QuitPromptOpen() const { return impl_->quit_prompt; }

std::size_t EditorWorkspace::QuitUnsavedCount() const { return impl_->quit_choices.size(); }

EditorWorkspace::QuitUnsavedItem EditorWorkspace::QuitUnsavedAt(std::size_t index) const {
    const Impl::QuitChoice& choice = impl_->quit_choices.at(index);
    return {choice.kind, choice.label, choice.save};
}

void EditorWorkspace::SetQuitUnsaved(std::size_t index, bool save) { impl_->quit_choices.at(index).save = save; }

bool EditorWorkspace::SaveAndQuit() {
    impl_->quit_error.clear();
    if (impl_->quit_choices.empty()) impl_->quit_choices = impl_->FindUnsaved();
    for (Impl::QuitChoice& choice : impl_->quit_choices) {
        if (!choice.save) continue;
        std::string error;
        if (!choice.commit(&error)) {
            impl_->quit_error = error.empty() ? "Couldn't save " + choice.label + "." : error;
            return false;
        }
    }
    impl_->autosaves.Clear(impl_->project_file); // a normal quit leaves nothing to recover
    impl_->autosave_dirty_seen = false;
    impl_->autosave_elapsed = 0.0f;
    impl_->quit_prompt = false;
    impl_->quit_choices.clear();
    if (on_quit_confirmed) on_quit_confirmed();
    return true;
}

void EditorWorkspace::QuitWithoutSaving() {
    impl_->autosaves.Clear(impl_->project_file);
    impl_->autosave_dirty_seen = false;
    impl_->autosave_elapsed = 0.0f;
    impl_->quit_prompt = false;
    if (on_quit_confirmed) on_quit_confirmed();
}

void EditorWorkspace::CancelQuit() { impl_->quit_prompt = false; }

void EditorWorkspace::DrawDataSafetyWindows() {
    Impl& impl = *impl_;
    if (impl.recovery_prompt) {
        if (!impl.recovery_prompt_opened) {
            ImGui::OpenPopup("Recover unsaved work?");
            impl.recovery_prompt_opened = true;
        }
        if (ImGui::BeginPopupModal("Recover unsaved work?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            const SceneAutosaveSlot& slot = impl.recovery_slot;
            ImGui::TextUnformatted("The last session ended with unsaved changes.");
            const std::string from = slot.source.empty() ? std::string("a scene that was never saved") : slot.source.string();
            ImGui::TextWrapped("An autosave of %s is newer than the scene on disk: %zu entities%s%s.", from.c_str(), slot.entities,
                               slot.saved.empty() ? "" : ", saved ", slot.saved.c_str());
            if (!impl.scene_panel->Status().empty()) ImGui::TextWrapped("%s", impl.scene_panel->Status().c_str());
            ImGui::Separator();
            if (ImGui::Button("Recover the autosave")) {
                if (RecoverAutosave()) {
                    impl.recovery_prompt = false;
                    ImGui::CloseCurrentPopup();
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("Discard it")) {
                DiscardAutosave();
                impl.recovery_prompt = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Not now")) {
                impl.recovery_prompt = false;
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (!impl.recovery_prompt) impl.recovery_prompt_opened = false;
    }
    if (impl.quit_prompt) {
        if (!impl.quit_prompt_opened) {
            ImGui::OpenPopup("Quit Aether Editor?");
            impl.quit_prompt_opened = true;
        }
        if (ImGui::BeginPopupModal("Quit Aether Editor?", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::TextUnformatted("Checked documents are saved. The others keep their files as they are.");
            for (std::size_t i = 0; i < impl.quit_choices.size(); ++i) {
                Impl::QuitChoice& choice = impl.quit_choices[i];
                ImGui::PushID(static_cast<int>(i));
                ImGui::Checkbox(choice.label.c_str(), &choice.save);
                ImGui::SameLine();
                ImGui::TextDisabled("%s", choice.kind.c_str());
                ImGui::PopID();
            }
            if (impl.scene_panel != nullptr && !impl.scene_panel->Status().empty())
                ImGui::TextWrapped("%s", impl.scene_panel->Status().c_str());
            if (!impl.quit_error.empty()) ImGui::TextWrapped("%s", impl.quit_error.c_str());
            ImGui::Separator();
            if (ImGui::Button("Save and quit")) {
                if (SaveAndQuit()) ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Quit without saving")) {
                QuitWithoutSaving();
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) {
                CancelQuit();
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }
        if (!impl.quit_prompt) impl.quit_prompt_opened = false;
    }
    DrawPreferences();
}

// The project hub: the projects opened recently, a path field for the platforms with no picker (and a Browse button
// where there is one), and the template list for a new project. Opening or creating one closes the window.
void EditorWorkspace::DrawProjectHub() {
    Impl& impl = *impl_;
    ImGui::SetNextWindowSize(ImVec2(780, 620), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Project Hub", &project_hub_open)) {
        ImGui::End();
        return;
    }

    ImGui::TextDisabled("%s", impl.project_file.empty() ? "No project is open."
                                                       : ("Open project: " + impl.project_file.string()).c_str());

    ImGui::SeparatorText("Open a project");
    FileDialog* picker = impl.Picker();
    const bool has_picker = picker != nullptr && picker->Available();
    if (has_picker && ImGui::Button("Browse...")) {
        const std::optional<std::filesystem::path> picked = PickProjectFile();
        if (picked && !picked->empty()) impl.hub_path = picked->string();
    }
    if (has_picker) ImGui::SameLine();
    ImGui::SetNextItemWidth(-90.0f);
    const bool submitted = ImGui::InputTextWithHint("##hub_path", "Path to an .aproject file", &impl.hub_path,
                                                    ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    bool opened = false;
    if (ImGui::Button("Open") || submitted) {
        const std::filesystem::path file(impl.hub_path);
        if (file.empty()) {
            impl.hub_status = "Type a project path (or use Browse) first.";
        } else if (OpenProject(file)) {
            opened = true;
        } else {
            impl.hub_status = "Could not open " + file.filename().string() + "; see Messages for the reason.";
        }
    }

    ImGui::SeparatorText("Recent projects");
    const std::vector<std::filesystem::path>& entries = impl.recents.Entries();
    if (entries.empty()) {
        ImGui::TextDisabled("Nothing here yet. A project opened or created here is listed next time.");
    } else {
        std::filesystem::path chosen;
        std::optional<std::filesystem::path> to_remove;
        bool any_missing = false;
        if (ImGui::BeginTable("##recent_projects", 3,
                              ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg | ImGuiTableFlags_SizingStretchProp)) {
            ImGui::TableSetupColumn("Project");
            ImGui::TableSetupColumn("Folder");
            ImGui::TableSetupColumn("", ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableHeadersRow();
            for (std::size_t i = 0; i < entries.size(); ++i) {
                const std::filesystem::path& entry = entries[i];
                const bool exists = std::filesystem::is_regular_file(entry);
                any_missing |= !exists;
                ImGui::PushID(static_cast<int>(i));
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::BeginDisabled(!exists);
                if (ImGui::Selectable(entry.stem().string().c_str())) chosen = entry;
                ImGui::EndDisabled();
                if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", entry.string().c_str());
                ImGui::TableSetColumnIndex(1);
                ImGui::TextDisabled("%s", entry.parent_path().string().c_str());
                ImGui::TableSetColumnIndex(2);
                if (!exists) ImGui::TextDisabled("Missing");
                ImGui::SameLine();
                if (ImGui::SmallButton("Remove")) to_remove = entry;
                ImGui::PopID();
            }
            ImGui::EndTable();
        }
        // Remove before opening: OpenProject moves the chosen entry to the front, which reorders the list.
        if (to_remove) {
            impl.recents.Remove(*to_remove);
            impl.SaveRecents();
        }
        if (!chosen.empty()) {
            if (OpenProject(chosen)) {
                opened = true;
            } else {
                impl.hub_status = "Could not open " + chosen.filename().string() + "; see Messages for the reason.";
            }
        }
        if (any_missing && ImGui::Button("Remove missing projects")) {
            const std::size_t removed = RemoveMissingProjects();
            impl.hub_status = std::to_string(removed) + " missing project(s) removed.";
        }
    }

    ImGui::SeparatorText("Create a project from a template");
    impl.new_project.Draw();

    if (!impl.hub_status.empty()) ImGui::TextColored(ImVec4(1.0f, 0.7f, 0.3f, 1.0f), "%s", impl.hub_status.c_str());

    if (opened) project_hub_open = false;
    ImGui::End();
}

// The cheat sheet is the command table's chorded rows, grouped by menu, so a chord the editor no longer has cannot stay
// listed and a new one appears without a second edit. The Where column is what a reader needs to know: a Scene chord
// does nothing until the Scene tool has focus.
void EditorWorkspace::DrawShortcutCheatSheet() {
    ImGui::SetNextWindowSize(ImVec2(480, 580), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("Keyboard Shortcuts", &shortcuts_open)) {
        ImGui::End();
        return;
    }
    ImGui::TextWrapped("Every chord the editor answers to. A chord fires where its context has focus.");
    if (ImGui::BeginTable("##shortcuts", 3,
                          ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_SizingStretchProp)) {
        ImGui::TableSetupColumn("Shortcut", ImGuiTableColumnFlags_WidthFixed, 120.0f);
        ImGui::TableSetupColumn("Command");
        ImGui::TableSetupColumn("Where", ImGuiTableColumnFlags_WidthFixed, 120.0f);
        ImGui::TableHeadersRow();
        std::string menu;
        for (const ShortcutRow& row : impl_->commands.Shortcuts()) {
            if (row.menu != menu) {
                menu = row.menu;
                ImGui::TableNextRow();
                ImGui::TableSetColumnIndex(0);
                ImGui::TextDisabled("%s", menu.c_str());
            }
            ImGui::TableNextRow();
            ImGui::TableSetColumnIndex(0);
            ImGui::TextUnformatted(row.chord.c_str());
            ImGui::TableSetColumnIndex(1);
            ImGui::TextUnformatted(row.label.c_str());
            ImGui::TableSetColumnIndex(2);
            ImGui::TextDisabled("%s", CommandScopeName(row.scope));
        }
        ImGui::EndTable();
    }
    if (const Command* palette = impl_->commands.Find("view.command_palette"); palette != nullptr) {
        ImGui::TextDisabled("The command palette (%s) also lists commands without a chord.", palette->chord.ToString().c_str());
    }
    ImGui::End();
}

void EditorWorkspace::DrawAbout() {
    ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_FirstUseEver);
    if (!ImGui::Begin("About Aether Editor", &about_open, ImGuiWindowFlags_AlwaysAutoResize)) {
        ImGui::End();
        return;
    }
    ImGui::TextUnformatted("Aether Editor");
    ImGui::Separator();
    ImGui::Text("Engine %s", kEngineVersion);
#if defined(NDEBUG)
    ImGui::TextDisabled("Release build");
#else
    ImGui::TextDisabled("Debug build (assertions on)");
#endif
    ImGui::Text("%zu tools", ToolCount());
    ImGui::TextDisabled("Project: %s", impl_->project_file.empty() ? "none" : impl_->project_file.string().c_str());
    ImGui::Separator();
    if (ImGui::Button("Keyboard Shortcuts")) shortcuts_open = true;
    ImGui::SameLine();
    if (ImGui::Button("Close")) about_open = false;
    ImGui::TextDisabled("Design docs: docs/design/EDITOR_UI.md and docs/design/EDITOR_PARITY_AUDIT.md");
    ImGui::End();
}

void EditorWorkspace::DrawPreferences() {
    if (!preferences_open) return;
    ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_FirstUseEver);
    if (ImGui::Begin("Preferences", &preferences_open, ImGuiWindowFlags_AlwaysAutoResize)) {
        EditorSettings& settings = impl_->editor_settings;
        ImGui::TextUnformatted("Autosave");
        bool changed = ImGui::Checkbox("Autosave while the scene has unsaved changes", &settings.autosave_enabled);
        ImGui::BeginDisabled(!settings.autosave_enabled);
        ImGui::SliderFloat("Every (seconds)", &settings.autosave_interval_seconds, EditorSettings::kMinAutosaveSeconds,
                           EditorSettings::kMaxAutosaveSeconds, "%.0f s");
        changed |= ImGui::IsItemDeactivatedAfterEdit(); // once, when the drag ends, not every frame of it
        ImGui::EndDisabled();
        ImGui::BeginDisabled(impl_->scene_panel == nullptr || !ActiveDocument().IsDirty());
        if (ImGui::Button("Autosave now") && impl_->WriteAutosave()) ImGui::SetItemTooltip("Written to the recovery slot");
        ImGui::EndDisabled();
        ImGui::SameLine();
        ImGui::TextDisabled("%s", HasRecoverableAutosave() ? "A recovery autosave is on disk." : "No recovery autosave is on disk.");
        if (changed) {
            settings.Normalize();
            SaveSettings();
        }
    }
    ImGui::End();
}

} // namespace aether::editor
