#pragma once

#include "aether/cook/cooker.h"
#include "aether/player/camera_shake.h"
#include "aether/ecs/world.h"
#include "aether/input/actions.h"
#include "aether/kit/kit.h"
#include "aether/gameplay/gameplay_ability.h"
#include "aether/gameplay/gameplay_effect.h"
#if AETHER_KIT_INVENTORY
#include "aether/inventory/item_def.h"
#endif
#if AETHER_KIT_QUESTS
#include "aether/quests/quest_def.h"
#endif
#if AETHER_KIT_CHECKPOINTS
#include "aether/checkpoints/checkpoint_system.h"
#endif
#if AETHER_KIT_SPAWNER
#include "aether/spawner/spawner_system.h"
#endif
#if AETHER_KIT_ACHIEVEMENTS
#include "aether/achievements/achievement_def.h"
#endif
#if AETHER_KIT_TIMEOFDAY
#include "aether/timeofday/world_clock.h"
#endif
#if AETHER_KIT_WEATHER
#include "aether/weather/weather_system.h"
#endif
#if AETHER_KIT_DIALOGUE
#include "aether/dialogue/dialogue_def.h"
#endif
#if AETHER_KIT_LOOT
#include "aether/loot/loot_table.h"
#endif
#if AETHER_KIT_CRAFTING
#include "aether/crafting/recipe_def.h"
#endif
#include "aether/input/bindings.h"
#include "aether/math/math.h"
#include "aether/pak/vfs.h"
#include "aether/loc/localization.h"
#include "aether/platform/lifecycle.h"
#include "aether/plugin/plugin.h"
#include "aether/player/settings_apply.h"
#include "aether/player/user_paths.h"
#include "aether/project/project.h"
#include "aether/save/save_system.h"
#include "aether/save/settings.h"
#include "aether/save/world_state.h"
#include "aether/scene/entity_guid.h"
#include "aether/scene/lifecycle.h"
#include "aether/scene/prefab.h"
#include "aether/scene/scheduler.h"
#include "aether/sequencer/sequence.h"
#include "aether/sprite2d/atlas.h"
#include "aether/sprite2d/tilemap.h"

#include <array>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <functional>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace aether::ui {
class Viewport;
}

// The player's game runtime (Phase 25 step 4
// §25.4): a cooked game, without the editor. GamePackage mounts the cooked
// .apak archives and reads their Manifest.json; Game loads the startup
// scene from them (prefab instances resolved from the archives too) and
// runs it on the fixed-timestep frame loop, with physics when the engine
// has it. The aether_player executable puts a window around this.

namespace aether::sprite2d {
class Physics2D;
}

namespace aether {
class PhysicsScene;
}

namespace aether::audio {
class AudioSystem;
}

namespace aether::anim {
class AnimationSystem;
}

namespace aether::vfx {
class ParticleWorld;
}

namespace aether::gas {
class AttributeSystem;
class EffectSystem;
class AbilitySystem;
}

namespace aether::player {

// Manifest.json, as the cooker writes it (§25.2).
struct GameManifest {
    struct Asset {
        std::string guid;
        std::string path;
        std::string importer;
        bool imported = false;
        std::string cooked; // its cooked form in the archive (Cooked/<guid>.atex), or empty
        std::string cooked_format;
        // What importing it made (a model's meshes and materials): the key ("mesh:0"), the importer ("Mesh") and the GUID, whose cooked form is Cooked/<guid>.amesh for a mesh.
        struct SubAsset {
            std::string guid;
            std::string key;
            std::string importer;
        };
        std::vector<SubAsset> sub_assets;
    };
    std::string project;
    cook::BuildConfiguration configuration = cook::BuildConfiguration::Development;
    std::string startup_scene;
    f32 fixed_timestep_hz = 60.0f;
    Vec3 gravity{0.0f, -9.81f, 0.0f};
    std::vector<std::string> layers;
    std::vector<u32> collision_matrix;
    // The window (§25.5): the title is the project's name unless set.
    std::string window_title;
    u32 window_width = 1280;
    u32 window_height = 720;
    bool vsync = true;
    std::vector<QualityPreset> quality_presets;
    std::string default_quality;
    // The enabled plugins, and the runtime modules to start, in order (§26.1).
    std::vector<std::string> plugins;
    std::vector<std::string> modules;
    std::vector<Asset> assets;
};

bool ParseGameManifest(std::string_view text, GameManifest& out, std::string* error = nullptr);

// The preset to run with: `requested` if it names one, else the manifest's
// default, else the first; null when there are none.
// The size to draw a window of `window_width` x `window_height` at for a quality preset's resolution scale: each side scaled and rounded, at least
// 1, and the scale held to 0.25 to 1 (a window is never drawn larger than it is).
struct RenderSize {
    u32 width = 1, height = 1;
};
RenderSize ScaledRenderSize(u32 window_width, u32 window_height, f32 resolution_scale);
const QualityPreset* ChooseQuality(const GameManifest& manifest, const std::string& requested = "");

// The cooked game's files: one or more mounted .apak archives (or folders,
// for a loose cook), later mounts with a higher priority winning.
class GamePackage {
public:
    // A key for encrypted archives (§25.6); give it before mounting them.
    void AddKey(const pak::PakKey& key) { vfs_.AddKey(key); }
    // Mounts an archive or a folder; false (and `error`) if it can't.
    bool Mount(const std::string& source, int priority = 0, std::string* error = nullptr);
    // Every .apak in `directory`, sorted by name, so a later name (a patch) wins.
    static std::vector<std::string> FindPaks(const std::filesystem::path& directory);

    // Reads and parses Manifest.json from the mounts, then merges each
    // mounted DLC's DLC/<name>.json (its assets join the manifest's).
    bool LoadManifest(std::string* error = nullptr);
    // The DLCs merged, by name.
    const std::vector<std::string>& Dlcs() const { return dlcs_; }
    const GameManifest& Manifest() const { return manifest_; }
    bool HasManifest() const { return has_manifest_; }

    // A cooked asset by its project path, or by GUID; null if it wasn't cooked.
    const GameManifest::Asset* FindAsset(std::string_view path) const;
    const GameManifest::Asset* FindAssetByGuid(std::string_view guid) const;
    // Content/<path>: an asset's (or a helper file's) bytes.
    bool ReadContent(const std::string& path, std::vector<u8>& out, std::string* error = nullptr) const;
    // The path of `path`'s variant for `language` (Textures/logo.fr.png for
    // Textures/logo.png), trying the language's fallback chain (§29.6), else `path`
    // itself. Only cooked assets count.
    std::string LocalizedPath(const std::string& path, const std::string& language, const std::string& default_language = "en") const;
    // Serves `bytes` as the content file `path` instead of whatever the archives hold (or nothing): what an editor uses to run the scene it has open
    // in memory, without saving or cooking it. ReadContent (and so Game::LoadScene) sees it first. Setting the same path again replaces it.
    void SetContentOverride(const std::string& path, std::vector<u8> bytes);
    void ClearContentOverrides();
    // ReadContent of LocalizedPath.
    bool ReadContentLocalized(const std::string& path, const std::string& language, std::vector<u8>& out, std::string* error = nullptr) const;

    pak::VirtualFileSystem& Files() { return vfs_; }
    const pak::VirtualFileSystem& Files() const { return vfs_; }

private:
    pak::VirtualFileSystem vfs_;
    std::map<std::string, std::vector<u8>> content_overrides_;
    GameManifest manifest_;
    bool has_manifest_ = false;
    std::vector<std::string> dlcs_;
    std::unordered_map<std::string, usize> by_path_, by_guid_;
};

struct GameStats {
    u64 frames = 0;
    u64 fixed_steps = 0;
    f64 time = 0.0;
    usize entities = 0;
    usize prefab_instances = 0;
    usize physics_bodies = 0;
    // Scripts and Blueprints (§26.4): what's running, and what has gone wrong
    // (a compile error, a runtime error in a callback). Errors don't stop play.
    usize script_instances = 0;
    usize script_errors = 0;
    usize blueprint_instances = 0;
    usize blueprint_errors = 0;
    // How long the script callbacks that ran in the last frame took, in milliseconds (the editor's PIE stats row).
    f32 script_ms = 0.0f;
};

// A runtime error with what it points at, so a host can turn it into a link: the entity a script callback failed on (its
// GUID as text; empty when the error is not about one entity) and the callback's name. Blueprint errors carry no entity.
struct RuntimeError {
    std::string text;
    std::string callback;
    std::string entity_guid;
    std::string entity_name;
};

class Game {
public:
    struct RebindableInput {
        std::string context;
        std::string action;
        u32 slot = 0;
        input::Key default_key = input::Key::None;
        input::Key current_key = input::Key::None;
    };

    explicit Game(GamePackage& package);
    ~Game();
    Game(const Game&) = delete;
    Game& operator=(const Game&) = delete;

    // The manifest's startup scene.
    bool LoadStartupScene(std::string* error = nullptr);
    // Replaces the world with a cooked scene (JSON or binary), its prefab
    // instances resolved from the package. Ends play first if it's running.
    bool LoadScene(const std::string& path, std::string* error = nullptr);
    const std::string& SceneName() const { return scene_; }
    // Asks for another scene to take this one's place at the start of the next Tick (never mid-frame: a script that asks is one of the things the swap
    // ends). False, changing nothing, if the package has no such file. A scene that is there but will not load (it does not parse) leaves the current one
    // running and adds a warning. This is what the scripts' Scene.Load calls.
    // `spawn` names an entity of the new scene: the character (the entity with a CharacterMovement) is moved to it before play begins.
    bool RequestScene(const std::string& path, const std::string& spawn = {});

    // OnCreate/OnEnable/OnStart for the scene's entities; physics bodies are made then.
    void BeginPlay();
    void EndPlay();
    bool IsPlaying() const { return lifecycle_ && lifecycle_->IsPlaying(); }

    // Borrowed from this instance, never the process-global active systems. Re-query after Tick or a scene load.
    struct GameplayDebugContext {
        World* world = nullptr;
        gas::AttributeSystem* attributes = nullptr;
        gas::EffectSystem* effects = nullptr;
        gas::AbilitySystem* abilities = nullptr;
        const gas::EffectLibrary* effect_library = nullptr;
        const gas::AbilityLibrary* ability_library = nullptr;
        u64 world_generation = 0; // distinguishes replacement worlds even if their addresses are reused
    };
    GameplayDebugContext GameplayForDebugging() const;

    // One frame of `dt` seconds: PreUpdate, the fixed steps owed (physics,
    // then lifecycle FixedUpdate), Update, LateUpdate, PreRender.
    FrameContext Tick(f32 dt);
    // Pause keeps input available to menus while simulation/time stay frozen.
    void SetPaused(bool paused) { paused_ = paused; }
    bool IsPaused() const { return paused_; }
    bool ExitRequested() const { return exit_requested_; }

    World& GetWorld() { return *world_; }
    GuidIndex& Guids() { return guids_; }
    // The camera shake the scripts' Camera.Shake feeds; applied to the active camera after each frame's scripts (see camera_shake.h).
    player::CameraShake& Shake() { return shake_; }
    Lifecycle& GetLifecycle() { return *lifecycle_; }
    // Add game systems here, before the first Tick.
    SystemScheduler& Systems() { return scheduler_; }
    GameStats Stats() const;
    // Problems found while loading (an unresolved prefab instance, ...).
    const std::vector<std::string>& Warnings() const { return warnings_; }
    static bool HasPhysics();
    // Whether this player was built with Luau scripting.
    static bool HasScripting();

    // 2D physics (§26.6): bodies and colliders in the scene, with the solid
    // cells of its tilemaps, step with the 3D physics each fixed step, and
    // PlatformerController2D entities are driven by the "Move" (x axis) and
    // "Jump" actions. Null before a scene is loaded.
    sprite2d::Physics2D* Physics2D() { return physics2d_.get(); }
    // 3D scene queries (when the Physics module is linked); null until a
    // scene is loaded or when this player was built without Physics.
    PhysicsScene* PhysicsQueries();
    // Shipped UDP clients receive authoritative Jolt state from accepted snapshots.
    // Opt-in only: keep physics queries/bodies, but never locally step Jolt or
    // character simulation. Single-player (including Evervale) stays unchanged.
    void SetAuthoritativePhysicsClient(bool enabled) { authoritative_physics_client_ = enabled; }

    // Input (§26.4). The host (the window, or a test) sets keys, buttons and
    // mouse movement here before each Tick; the game's actions come from the
    // cooked .aaction and .amapping assets (every context is active, in name
    // order), and scripts read them through Input.*.
    input::InputState& Input() { return input_state_; }
    input::InputSystem& InputActions() { return input_; }
    // Host platform code installs its device mapping here. Luau can request
    // semantic effects with Input.PlayHaptic(...); it returns false when the
    // host has no haptic backend.
    input::Haptics& HapticFeedback() { return input_.HapticFeedback(); }
    const input::InputAssetLibrary& InputAssets() const { return input_library_; }
    // Bindings in context/action order, with the player's overrides applied.
    std::vector<RebindableInput> RebindableInputs() const;
    // The AI debugger (M8.8): per AI entity, the state its script reports
    // (AI.SetDebugState), what its AIPerception knows and targets, and the
    // path Nav.MoveTowards walks it along. Empty without scripting.
    struct AiDebugInfo {
        Entity entity;
        std::string state;
        bool has_perception = false;
        Entity target;
        std::vector<Entity> known;
        std::vector<Vec3> path; // corners; empty when it has no path
        usize next_corner = 0;  // the corner it is walking to (== path.size(): arrived)
        bool path_complete = false;
        Vec3 goal;
    };
    std::vector<AiDebugInfo> AiDebug() const;
    // Script and Blueprint problems, as text.
    std::vector<std::string> ScriptErrors() const;
    std::vector<std::string> BlueprintErrors() const;
    // Script errors with their origins (see RuntimeError), then Blueprint errors; what an editor's error overlay links from.
    std::vector<RuntimeError> RuntimeErrors() const;
    // The manifest's runtime modules, started before the first scene loads
    // (and shut down with the game). Missing ones are warnings.
    std::vector<std::string> StartModules();
    std::vector<std::string> StartedModules() const;

    // Saving (Phase 28 step 6, §28.7). Give the game its player folders and it
    // opens a SaveSystem over `paths.saves` and a settings store over
    // `paths.settings`. The game's Blueprints and Luau always use its own
    // save service, whose world context follows each loaded scene. The service
    // is also made active for standalone native callers. Without this call
    // Saves() is null even if another game has a save service. Folders are
    // made on the first write.
    void SetUserPaths(const UserPaths& paths);
    save::SaveSystem* Saves() { return saves_.get(); }
    // The on-screen UI (§18.4): the layouts (.aui) that WidgetComponent entities show, run by a UISystem for this scene (the active one, which
    // the Luau `UI` table and the Blueprint UI library act on) and updated each frame. The player draws it over the scene when it has layers,
    // in place of the built-in HUD. Null before the first scene is loaded.
    ui::Viewport* Ui();

    // The platform's events (§45.2): the host (a phone's activity, or a test through platform::MockLifecycleBackend) dispatches Suspend, Resume
    // and MemoryPressure here. On Suspend the game stops advancing (Tick returns at once with no time passing), audio output stops, and queued
    // saves are written before the call returns. On Resume audio restarts and the first Tick after it ignores the time that went by, so the
    // game does not jump ahead. MemoryPressure is counted and passed to anything that subscribed (the renderer answers a Critical one
    // by freeing its GPU textures before the next frame: models fall back to untextured white until the game is restarted, UI images reload on
    // demand). Subscribe to react to the events yourself.
    // Replace the game's owned lifecycle service with the host's shared
    // platform service. The referenced service must outlive this Game.
    void UsePlatformLifecycle(platform::PlatformLifecycle& lifecycle);
    platform::PlatformLifecycle& Platform() { return *platform_lifecycle_; }
    bool Suspended() const { return platform_lifecycle_->Suspended(); }
    // The UI is laid out in the swap chain's pixels and pointers arrive in window pixels. With a quality preset's resolution scale the two differ
    // (a 1280 x 720 window drawn into 960 x 540); the host sets how many UI pixels one window pixel is (0.75 there) and pointers are scaled by it
    // for the UI's hit tests. 1 by default.
    void SetUiPointerScale(f32 x, f32 y) { ui_pointer_scale_x_ = x > 0.0f ? x : 1.0f, ui_pointer_scale_y_ = y > 0.0f ? y : 1.0f; }
    u32 MemoryPressureEvents() const { return memory_pressure_events_; }
    u32 CriticalMemoryPressureEvents() const { return critical_memory_pressure_events_; } // the renderer frees textures when this goes up
    // The package path of an image a layout uses (a quad of the UI's draw list carries its id as `texture`, ids start at 1); empty if unknown. The
    // renderer turns these into textures when it draws the UI.
    std::string UiImagePath(u32 id) const;
    // The game's text (§29.2): the cooked `.astrings` tables merged, and the
    // language, which follows Settings().language both ways. Always there; made
    // the active Localization (the one Blueprints and scripts use) for this game's life.
    loc::Localization& Localization() { return *localization_; }
    // A cooked asset's path for the game's current language (§29.6): its variant if
    // there is one, else the asset itself.
    // The dialogue line a playing sequence's Subtitle track shows now (§27, M8.7),
    // translated into the current language, and its speaker; empty when there is
    // none or Settings().subtitles is off. Updated by the sequencer each frame;
    // each change is logged ("Subtitle shown: <key>" / "Subtitle hidden").
    const std::string& Subtitle() const { return subtitle_text_; }
    const std::string& SubtitleSpeaker() const { return subtitle_speaker_; }
    std::string LocalizedAsset(const std::string& path) const { return package_.LocalizedPath(path, localization_->Language()); }
    // The player's settings (always there; Load/Save are the host's to call).
    save::SettingsStore<save::GameSettings>& Settings() { return *settings_; }
    // Loads the settings file and applies it through `targets` (kept: later
    // changes made with Settings().Set apply to them too). Returns the
    // warnings (a damaged file gives the defaults, with a line saying so).
    std::vector<std::string> LoadSettings(const SettingsTargets& targets);

    // The existing audio system over cooked WAV/Ogg/FLAC and .acue assets.
    // Tests/headless games render deterministically on Tick; the window host
    // starts device output explicitly. Scene replacement stops the old output.
    audio::AudioSystem* AudioSystem();
    // The 2D cues sequences are playing now (Audio keys on tracks bound to no
    // entity, such as dialogue): the cue asset and its handle in
    // AudioSystem()->Player(). For tests, tools and the debugger.
    struct SequenceCue {
        std::string cue;
        u32 handle = 0; // an audio::CueHandle
    };
    std::vector<SequenceCue> SequenceCues() const;
    // Every Animator's graph (M8.6): parameters from scripts and Blueprints, montages
    // from sequences' Animation tracks. Null before a scene starts. Each state
    // change is logged ("Anim state: <entity> <machine>: <from> -> <to>"), and
    // montages ("Anim montage started: <montage>", "... ended: <montage>").
    anim::AnimationSystem* Animation();
    // Every ParticleSystem component (M8.7): placed in the scene, spawned by
    // Blueprints (Particles library) or by sequences' Vfx tracks. Particle
    // systems (.avfx) load from the package by path on first use; the world is
    // stepped after the characters animate, so attached effects follow them.
    // Sequence effects are logged ("Sequence vfx started: <asset>", "...
    // stopped: <asset>") and finished ones ("Vfx finished: <asset>"). Its
    // BuildRenderData is the draw data for a renderer's particle pass. Null
    // before a scene starts.
    vfx::ParticleWorld* Particles();
    bool StartAudioOutput(std::string* error = nullptr);

private:
    const PrefabData* FindPrefab(const assets::AssetGuid& guid);
    // A new instance of a package prefab, by path, at `place` (null entity, and a warning the first time, for a path that is no prefab). The
    // Spawner kit's spawns come through here.
    Entity SpawnPrefab(const std::string& path, const Transform& place);
    // A level sequence by asset path (cached for the scene; null with a warning if unreadable).
    const seq::LevelSequence* FindSequence(const std::string& path);
    void BuildFrame();
    void UpdateProofMenu(); // AETHER-01 content UI over existing input/settings/save APIs
    void BuildRuntimeStages();
    void LoadInputAssets();
    void WatchSettingsLanguage(); // the settings' language is the Localization's
    void LoadLocalization(); // every StringTable asset in the package, once
    void LoadKitAssets();   // loads gameplay definitions through the kit registry
    // (Re)activates every input context with the settings' rebinds applied.
    void ActivateInputContexts();
    void StartRuntime(); // scripts and Blueprints for the loaded scene
    void ApplyAudioSettings();
    void BuildKits();    // adds the kits this build has and orders them
    void CreateKitRuntime();
    void AddInventoryStage();
    void AddInteractionStage();
    void AddQuestsStage();
    void AddTimeOfDayStage();
    void AddWeatherStage();
    void AddFireStage();
    void AddSpawnerStage();
    void AddCheckpointsStage();
    // A kit stage as the registry describes it: its name and `after` list, for the system that runs it.
    void ApplyKitStage(SystemDesc& system, const std::string& name) const;

    GamePackage& package_;
    std::unique_ptr<World> world_;
    GuidIndex guids_;
    player::CameraShake shake_;
    std::unique_ptr<Lifecycle> lifecycle_;
    SystemScheduler scheduler_;
    kit::KitRegistry kits_; // the gameplay kits this build has (Phase 37 step 4)
    std::unique_ptr<FrameLoop> loop_;
    std::unordered_map<assets::AssetGuid, std::unique_ptr<PrefabData>> prefabs_;
    std::unordered_map<std::string, std::unique_ptr<seq::LevelSequence>> sequences_;
    std::string scene_;
    std::string pending_spawn_;
    std::string pending_scene_; // asked for by RequestScene, swapped in at the start of the next Tick
    void ApplyPendingScene();
    void PlaceCharacterAt(const std::string& spawn);
    std::vector<std::string> warnings_;
    usize prefab_instances_ = 0;
    GameStats stats_;
    FrameContext last_frame_;
    bool paused_ = false, exit_requested_ = false;
    bool authoritative_physics_client_ = false;
    i32 proof_menu_ = 0, proof_menu_row_ = 0, proof_settings_status_ = 0;
    input::KeyCapture proof_key_capture_;
    bool proof_key_capture_active_ = false;
    std::string proof_capture_context_, proof_capture_action_;
    u32 proof_capture_slot_ = 0;
    input::InputState menu_previous_;
    bool proof_load_input_ = false, proof_new_input_ = false;
    struct Physics;
    std::unique_ptr<Physics> physics_;
    std::unique_ptr<sprite2d::Physics2D> physics2d_;
    std::unordered_map<assets::AssetGuid, std::unique_ptr<sprite2d::TilemapData>> tilemaps_;
    std::unordered_map<assets::AssetGuid, std::unique_ptr<sprite2d::Tileset>> tilesets_;
    // Sprite atlases, read from the package when a SpriteAnimator first plays a clip of one (null: not an atlas).
    std::unordered_map<assets::AssetGuid, std::unique_ptr<sprite2d::SpriteAtlas>> atlases_;
    std::vector<std::pair<std::string, std::unique_ptr<plugin::IModule>>> modules_;
    bool modules_started_ = false;

    // Declared before the scripts, which subscribe to it.
    input::InputSystem input_;
    input::InputState input_state_;
    input::InputAssetLibrary input_library_;
    gas::EffectLibrary effects_; // declared before runtime_, whose effect system refers to it
    std::vector<std::string> effect_warnings_;
    gas::AbilityLibrary abilities_;
#if AETHER_KIT_INVENTORY
    inv::ItemLibrary items_;
#endif
#if AETHER_KIT_QUESTS
    quest::QuestLibrary quests_;
#endif
#if AETHER_KIT_CHECKPOINTS
    std::function<std::string()> scene_name_function_; // the current scene, for the Checkpoints kit (set when the kit runtime is made)
#endif
#if AETHER_KIT_SPAWNER
    spawn::SpawnFunction spawn_function_; // what the Spawner kit calls to make a prefab appear (set when the kit runtime is made)
    std::unordered_set<std::string> missing_spawn_prefabs_;
#endif
#if AETHER_KIT_ACHIEVEMENTS
    ach::AchievementLibrary achievements_;
#endif
#if AETHER_KIT_TIMEOFDAY
    tod::WorldClock clock_; // the game's, not the scene's: it runs on through a scene change
#endif
#if AETHER_KIT_WEATHER
    weather::WeatherSystem weather_; // likewise the game's
#endif
#if AETHER_KIT_DIALOGUE
    dlg::DialogueLibrary dialogues_;
#endif
#if AETHER_KIT_LOOT
    loot::LootLibrary loot_tables_;
#endif
#if AETHER_KIT_CRAFTING
    craft::RecipeLibrary recipes_;
#endif
    bool kit_assets_loaded_ = false;
    bool input_loaded_ = false;
    struct Runtime;
    std::unique_ptr<Runtime> runtime_; // it holds references to the above
    // Saving: the world context points into the world, guids and lifecycle
    // above, so it is cleared before any of them goes.
    std::unique_ptr<loc::Localization> localization_;
    void UpdateSubtitle();
    const void* subtitle_key_ = nullptr; // the seq::SubtitleKey last translated
    std::string subtitle_language_, subtitle_text_, subtitle_speaker_;
    bool subtitle_enabled_ = true;
    u64 localization_listener_ = 0;
    bool localization_loaded_ = false;
    std::vector<std::string> localization_warnings_;
    UserPaths user_paths_;
    std::unique_ptr<save::SaveSystem> saves_;
    std::unique_ptr<save::SettingsStore<save::GameSettings>> settings_;
    save::WorldTracker tracker_;
    SettingsTargets settings_targets_;
    u64 settings_observer_ = 0;
    void RefreshSaveContext();
    void OnPlatformEvent(const platform::LifecycleMessage& message);
    platform::PlatformLifecycle platform_;
    platform::PlatformLifecycle* platform_lifecycle_ = &platform_;
    platform::PlatformLifecycle::Handle platform_listener_ = 0;
    bool audio_was_running_ = false; // output was on when the game was suspended
    bool pause_stopped_audio_ = false; // the pause menu stopped device output
    bool skip_next_dt_ = false;      // the first Tick after a resume
    u32 memory_pressure_events_ = 0;
    f32 ui_pointer_scale_x_ = 1.0f, ui_pointer_scale_y_ = 1.0f;
    u32 critical_memory_pressure_events_ = 0;
    // The UI's pointers and on-screen controls (§18.2): the pointers in input_state_ (the mouse, and each finger) drive the UI's widgets, and a
    // press the UI takes is hidden from gameplay (Key::MouseLeft is released); then VirtualStick and Button::hold_key widgets write the keys
    // they name, so on-screen controls feed the same actions as a keyboard or pad. Run at the start of each Tick, before the actions update.
    void UpdateUiPointers(f32 dt);
    void ApplyVirtualControls();
    std::array<input::InputState::Pointer, input::InputState::kMaxPointers> ui_pointers_{}; // as of the last Tick
    u64 ui_input_clear_generation_ = 0;
    std::array<bool, input::InputState::kMaxPointers> ui_pointer_used_{};                   // pressed on something the UI took
    struct HeldControl {
        const void* widget = nullptr; // identity only: the widget may be gone
        input::Key key_a = input::Key::None, key_b = input::Key::None;
        bool stick = false;
    };
    std::vector<HeldControl> ui_held_; // controls that wrote input last Tick
};

} // namespace aether::player
