#include "aether/assets/asset_guid.h"
#include "aether/core/log.h"
#include "aether/sprite2d/components.h"
#include "aether/sprite2d/physics2d.h"
#include "aether/audio/sound.h"
#include "aether/audio/backend.h"
#include "aether/audio/audio_system.h"
#include "aether/blueprint/system.h"
#include "aether/cook/cooker.h"
#include "aether/pak/pak.h"
#include "aether/player/game.h"
#include "aether/player/camera_shake.h"
#include "aether/player/frame_report.h"
#if AETHER_KIT_QUESTS
#include "aether/quests/quest_log.h"
#endif
#ifdef AETHER_TEST_HAS_INVENTORY
#include "aether/inventory/inventory.h"
#endif
#include "aether/project/project.h"
#include "aether/scene/components.h"
#include "aether/scene/gameplay.h"
#include "aether/platform/window.h"
#include "../player/src/package_textures.h"
#include "../player/src/normal_transform.h"
#include "../player/src/render_pose.h"
#include "../player/src/subtitle_hud.h"
#include "../player/src/pause_menu_layout.h"
#include "aether/cook/texture_cook.h"
#include "aether/scene/script_component.h"
#include "aether/sequencer/sequence.h"
#include "aether/sequencer/sequence_system.h"
#include "aether/ui/basic.h"
#include "aether/ui/controls.h"
#include "aether/ui/layout_file.h"
#include "aether/ui/panels.h"
#include "aether/ui/viewport.h"
#include "aether/ui/widget_system.h"
#include "aether/reflection/serialize.h"
#include "test_framework.h"
#include <limits>
#include <initializer_list>
#include <memory>
#include <vector>
#include <algorithm>
#include <functional>
#include <cstdlib>
#include <cstring>

#if AETHER_TEST_PLAYER_PHYSICS
#include "aether/physics/character.h"
#include "aether/physics/components.h"
#include "aether/physics/net_physics_bridge.h"
#include "aether/net/physics_state.h"
#include "aether/net/interpolation.h"
#include "aether/server/dedicated_server.h"
#endif

#include <nlohmann/json.hpp>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <thread>

// Phase 25 step 4: the player's runtime - the manifest, mounting cooked
// archives, the startup scene with its prefabs, and the frame loop.

using namespace aether;
using namespace aether::player;
using nlohmann::json;
namespace stdfs = std::filesystem;

#define CHECK(...) AETHER_CHECK((__VA_ARGS__))

namespace {

stdfs::path TestDir(const std::string& name) {
    const stdfs::path dir = stdfs::temp_directory_path() / "aether_player_tests" / name;
    stdfs::remove_all(dir);
    stdfs::create_directories(dir);
    return dir;
}

json Manifest(const std::string& startup, const std::string& prefab_guid, f32 hz = 60.0f) {
    return {{"$type", "CookManifest"},
            {"$version", 1},
            {"project", "Demo"},
            {"configuration", "Development"},
            {"startup_scene", startup},
            {"fixed_timestep_hz", hz},
            {"gravity", {0.0, -9.81, 0.0}},
            {"layers", {"Default"}},
            {"collision_matrix", json::array()},
            {"assets", json::array({{{"guid", prefab_guid}, {"path", "Prefabs/crate.aprefab"}, {"importer", "Prefab"}},
                                    {{"guid", assets::ToString(assets::NewAssetGuid())},
                                     {"path", "Scenes/start.ascene"},
                                     {"importer", "Scene"}}})},
            {"files", json::array()}};
}

json Transform3(f32 x, f32 y, f32 z) {
    return reflect::ToJson(Transform{Vec3(x, y, z), Quaternion::Identity()});
}

json TagsJson(const std::string& tag) {
    Tags t;
    t.names = {tag};
    return reflect::ToJson(t);
}

// A pak: the startup scene has a tagged player and an instance of a crate
// prefab, whose one entity sits at (1, 2, 3).
stdfs::path MakePak(const stdfs::path& dir, const std::string& name, f32 hz = 60.0f, const std::string& player_tag = "Player") {
    const std::string prefab = assets::ToString(assets::NewAssetGuid());
    const json crate = {{"$type", "Prefab"},
                        {"$version", 1},
                        {"entities", json::array({{{"id", 1}, {"parent", 0}, {"components", {{"Transform", Transform3(1, 2, 3)}}}}})}};
    const json scene = {{"$type", "Scene"},
                        {"$version", 1},
                        {"entities", json::array({{{"components", {{"Transform", Transform3(0, 0, 0)},
                                                                   {"Tags", TagsJson(player_tag)}}}},
                                                  {{"components", {{"PrefabInstance", {{"source", prefab}}}}}}})}};
    pak::PakWriter writer;
    writer.Add("Manifest.json", Manifest("Scenes/start.ascene", prefab, hz).dump(2));
    writer.Add("Content/Scenes/start.ascene", scene.dump(2));
    writer.Add("Content/Prefabs/crate.aprefab", crate.dump(2));
    const stdfs::path file = dir / name;
    std::string error;
    AETHER_CHECK(writer.Write(file.string(), &error));
    return file;
}

Entity FindTagged(World& world, const std::string& tag) {
    const std::vector<Entity> all = FindEntitiesWithTag(world, tag);
    return all.empty() ? Entity{} : all.front();
}

} // namespace

namespace {
struct AudioFixtureAsset {
    const char* path;
    const char* importer;
    assets::AssetGuid guid;
    std::string content;
};

stdfs::path MakeAudioPak(const stdfs::path& dir, bool sequence = false, bool bound = false, bool bad_wave = false,
                        std::initializer_list<AudioFixtureAsset> extra_assets = {}) {
    const EntityGuid emitter{0xA001, 0xB002};
    AudioSource source;
    source.cue = "Audio/tone.acue";
    source.auto_play = !sequence;
    SequenceComponent component;
    component.sequence = "Sequences/audio.asequence";
    component.auto_play = sequence;
    const json scene = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"guid", ToString(emitter)}, {"components", {{"Transform", Transform3(2, 0, 0)},
            {"Tags", TagsJson("Emitter")}, {"AudioSource", reflect::ToJson(source)}, {"AudioListener", reflect::ToJson(AudioListener{})}}}},
            {{"components", {{"SequenceComponent", reflect::ToJson(component)}}}}})}};
    audio::SoundCue cue;
    cue.name = "Tone";
    cue.root = 1;
    audio::CueNode wave;
    wave.id = 1;
    wave.sound = "Audio/tone.wav";
    cue.nodes.push_back(wave);
    seq::LevelSequence timeline;
    timeline.name = "Audio proof";
    timeline.duration = 2;
    seq::Track track;
    track.id = "sound";
    track.type = seq::TrackType::Audio;
    if (bound) track.binding = emitter;
    track.audio = {{0.1f, "Audio/tone.acue", seq::AudioAction::FadeIn, 0, 0.1f},
                   {0.8f, "Audio/tone.acue", seq::AudioAction::FadeOut, 0, 0.1f}};
    timeline.tracks.push_back(track);
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array();
    for (const auto* path : {"Scenes/start.ascene", "Audio/tone.wav", "Audio/tone.acue", "Sequences/audio.asequence"})
        manifest["assets"].push_back({{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", path}, {"importer", "Test"}});
    pak::PakWriter writer;
    for (const auto& asset : extra_assets) {
        manifest["assets"].push_back({{"guid", assets::ToString(asset.guid)}, {"path", asset.path}, {"importer", asset.importer}});
        CHECK(writer.Add(std::string("Content/") + asset.path, asset.content));
    }
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/Audio/tone.acue", audio::SaveCue(cue)));
    CHECK(writer.Add("Content/Sequences/audio.asequence", seq::SequenceToJson(timeline).dump()));
    if (bad_wave) CHECK(writer.Add("Content/Audio/tone.wav", std::string("invalid WAV")));
    else CHECK(writer.Add("Content/Audio/tone.wav", audio::EncodeWav(audio::GenerateTone(440, 2))));
    const auto path = dir / "Game.apak";
    CHECK(writer.Write(path.string()));
    return path;
}
}

AETHER_TEST(Player_PackagedTilemapResolvesSolidCells) {
    const auto dir = TestDir("PackagedTilemap");
    const auto map_guid = assets::NewAssetGuid(), tileset_guid = assets::NewAssetGuid();
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["configuration"] = "Shipping";
    manifest["assets"].push_back({{"guid", assets::ToString(map_guid)}, {"path", "World.atilemap"}, {"importer", "Tilemap"}});
    manifest["assets"].push_back({{"guid", assets::ToString(tileset_guid)}, {"path", "Ground.atileset"}, {"importer", "Tileset"}});
    const json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", json::array()}};
    const json map = {{"$type", "Tilemap"}, {"$version", 1}, {"tileset", assets::ToString(tileset_guid)},
                      {"size", {2, 1}}, {"layers", json::array({{{"cells", {-1, 0}}}})}};
    sprite2d::Tileset tileset;
    tileset.texture_width = tileset.texture_height = tileset.tile_width = tileset.tile_height = 16;
    tileset.SetSolid(0, true);
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/World.atilemap", map.dump()));
    CHECK(writer.Add("Content/Ground.atileset", sprite2d::TilesetToJson(tileset).dump()));
    const auto pak_file = dir / "Game.apak";
    if (!writer.Write(pak_file.string())) { CHECK(false); return; }

    GamePackage package;
    if (!package.Mount(pak_file.string())) { CHECK(false); return; }
    Game game(package);
    if (!game.LoadStartupScene() || !game.Physics2D()) { CHECK(false); return; }
    sprite2d::TilemapRenderer renderer;
    renderer.tilemap.guid = map_guid;
    game.GetWorld().CreateEntity(Transform{Vec3(), Quaternion::Identity()}, renderer);
    sprite2d::RayHit2D hit;
    CHECK(!game.Physics2D()->Raycast({0.5f, 2.0f}, {0.0f, -1.0f}, 3.0f, hit));
    CHECK(game.Physics2D()->Raycast({1.5f, 2.0f}, {0.0f, -1.0f}, 3.0f, hit));
    CHECK(hit.tile && hit.tile_x == 1 && hit.tile_y == 0 && std::abs(hit.distance - 1.0f) < 0.0001f);
}

AETHER_TEST(Player_BadSpriteAnimationAtlasExplainsTheProblemOnlyOnce) {
    const auto dir = TestDir("InvalidSpriteAtlas");
    const auto atlas_guid = assets::NewAssetGuid();
    const auto bounds_guid = assets::NewAssetGuid();
    const std::string path = "Sprites/DiagnosticDuplicate.aatlas";
    const std::string bounds_path = "Sprites/DiagnosticBounds.aatlas";
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"].push_back({{"guid", assets::ToString(atlas_guid)}, {"path", path}, {"importer", "SpriteAtlas"}});
    manifest["assets"].push_back({{"guid", assets::ToString(bounds_guid)}, {"path", bounds_path}, {"importer", "SpriteAtlas"}});
    const json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", json::array()}};
    auto atlas = sprite2d::AtlasFromGrid({}, 8, 8, 8, 8);
    atlas.clips = {{"run", {"frame_0"}, 8.0f, true}, {"run", {"frame_0"}, 10.0f, true}};
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/" + path, sprite2d::AtlasToJson(atlas).dump()));
    atlas.clips.pop_back();
    atlas.frames.front().x = 1; // the 8 px frame already stretches across the 8 px atlas
    CHECK(writer.Add("Content/" + bounds_path, sprite2d::AtlasToJson(atlas).dump()));
    const auto pak_file = dir / "Game.apak";
    if (!writer.Write(pak_file.string())) { CHECK(false); return; }

    GamePackage package;
    if (!package.Mount(pak_file.string())) { CHECK(false); return; }
    Game game(package);
    if (!game.LoadStartupScene()) { CHECK(false); return; }
    sprite2d::Sprite sprite;
    sprite.atlas.guid = atlas_guid;
    sprite2d::SpriteAnimator animator;
    sprite2d::PlayClip(animator, "run");
    game.GetWorld().CreateEntity(sprite, animator);
    game.GetWorld().CreateEntity(sprite, animator);
    sprite.atlas.guid = bounds_guid;
    game.GetWorld().CreateEntity(sprite, animator);
    game.GetWorld().CreateEntity(sprite, animator);
    game.GetWorld().CreateEntity(sprite2d::Sprite{}, animator); // unassigned atlas is not a package error
    game.BeginPlay();
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60);
    const std::string message = "Sprite atlas " + path + ": two clips named 'run'";
    CHECK(std::count(game.Warnings().begin(), game.Warnings().end(), message) == 1);
    const std::string bounds_message = "Sprite atlas " + bounds_path + ": frame 'frame_0' is outside the 8x8 atlas bounds";
    CHECK(std::count(game.Warnings().begin(), game.Warnings().end(), bounds_message) == 1);
    CHECK(game.Warnings().size() == 2);
    const auto logs = Logger::Instance().Recent();
    CHECK(std::count_if(logs.begin(), logs.end(), [&](const LogLine& line) {
        return line.level == LogLevel::Warn && line.category == "Player" && line.message == message;
    }) == 1);
}

AETHER_TEST(Player_MissingSpriteClipReportsItsAtlasWithoutLogSpam) {
    const auto guid = assets::NewAssetGuid();
    const std::string asset_path = "Sprites/Actions.aatlas";
    auto manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"].push_back({{"guid", assets::ToString(guid)}, {"path", asset_path}, {"importer", "SpriteAtlas"}});
    const json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", json::array()}};
    auto atlas = sprite2d::AtlasFromGrid({}, 8, 8, 8, 8);
    atlas.clips = {{"walk", {"frame_0"}, 8.0f, true}, {"empty", {}, 8.0f, true}};
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/" + asset_path, sprite2d::AtlasToJson(atlas).dump()));
    const auto pak_file = TestDir("MissingSpriteClip") / "Game.apak";
    if (!writer.Write(pak_file.string())) { CHECK(false); return; }

    GamePackage package;
    if (!package.Mount(pak_file.string())) { CHECK(false); return; }
    Game game(package);
    if (!game.LoadStartupScene()) { CHECK(false); return; }
    sprite2d::Sprite sprite;
    sprite.atlas.guid = guid;
    sprite2d::SpriteAnimator animator;
    for (const std::string_view name : {"obsolete", "obsolete", "empty", ""}) {
        sprite2d::PlayClip(animator, std::string(name));
        game.GetWorld().CreateEntity(sprite, animator);
    }
    sprite2d::PlayClip(animator, "walk");
    const Entity good = game.GetWorld().CreateEntity(sprite, animator);
    game.BeginPlay();
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60);
    const auto* animated = game.GetWorld().GetComponent<sprite2d::Sprite>(good);
    CHECK(animated && std::string_view(animated->frame) == "frame_0");
    CHECK(std::count(game.Warnings().begin(), game.Warnings().end(), "Sprite atlas Sprites/Actions.aatlas: clip 'obsolete' was not found") == 1);
    CHECK(std::count(game.Warnings().begin(), game.Warnings().end(), "Sprite atlas Sprites/Actions.aatlas: clip 'empty' has no frames") == 1);
    CHECK(game.Warnings().size() == 2);
}

AETHER_TEST(Player_CookedAudioSourceListenerSettingsAndSceneReload) {
    const auto dir = TestDir("Audio");
    GamePackage package;
    CHECK(package.Mount(MakeAudioPak(dir).string()));
    Game game(package);
    CHECK(game.LoadStartupScene());
    game.BeginPlay();
    for (int i = 0; i < 3; ++i) game.Tick(1.0f / 60);
    auto* system = game.AudioSystem();
    CHECK(system != nullptr);
    CHECK(system->Problems().empty());
    CHECK(system->ListenerEntity() == FindTagged(game.GetWorld(), "Emitter"));
    CHECK(system->GetListener().position.x == 2);
    CHECK(system->GetMixer().FramesRendered() >= 2300);
    CHECK(system->GetMixer().Meter(audio::kMasterBus).peak[0] > 0.1f);
    auto settings = game.Settings().Get();
    settings.master = 0;
    game.Settings().Set(settings);
    for (int i = 0; i < 5; ++i) game.Tick(1.0f / 60); // mixer ramps the gain change
    CHECK(system->GetMixer().BusVolume(audio::kMasterBus) == -80);
    CHECK(system->GetMixer().Meter(audio::kMasterBus).peak[0] < 0.001f);
    game.EndPlay();
    CHECK(system->Player().ActiveCount() == 0);
    CHECK(game.LoadStartupScene());
    game.BeginPlay();
    game.Tick(1.0f / 60);
    CHECK(game.AudioSystem()->GetMixer().BusVolume(audio::kMasterBus) == -80);
    CHECK(game.AudioSystem()->Problems().empty() && game.Warnings().empty());
}

AETHER_TEST(Player_BlueprintAudioStaysInItsOwnMixer) {
    const auto id = assets::NewAssetGuid();
    bp::Blueprint graph;
    graph.graphs.emplace_back().name = "EventGraph";
    bp::GraphBuilder build(graph.graphs.back());
    const auto begin = build.Add("Event.BeginPlay");
    const auto play = build.Add("Call.Native:Audio.PlaySound2D");
    const auto volume = build.Add("Call.Native:Audio.SetBusVolume");
    build.Connect(begin, "then", play, "exec").Connect(play, "then", volume, "exec");
    build.Default(play, "cue", "Audio/tone.acue").Default(play, "pitch", 1.0);
    build.Default(volume, "bus", "SFX").Default(volume, "volume_db", -9.0);

    GamePackage package;
    const auto pak = MakeAudioPak(TestDir("ScopedBlueprintAudio"), true, false, false,
                                  {{"Blueprints/Audio.abp", "Blueprint", id, bp::BlueprintToJson(graph).dump()}});
    if (!package.Mount(pak.string())) { CHECK(false); return; }
    Game a(package), b(package);
    if (!a.LoadStartupScene() || !b.LoadStartupScene()) { CHECK(false); return; }
    bp::BlueprintInstance instance;
    instance.blueprint.guid = id;
    a.GetWorld().CreateEntity(IdComponent{NewEntityGuid()}, instance);
    a.BeginPlay();
    CHECK(a.BlueprintErrors().empty());
    auto& mix_a = a.AudioSystem()->GetMixer();
    auto& mix_b = b.AudioSystem()->GetMixer();
    CHECK(a.AudioSystem()->Player().ActiveCount() == 1 && b.AudioSystem()->Player().ActiveCount() == 0);
    CHECK(mix_a.BusVolume(mix_a.FindBus("SFX")) == -9.0f && mix_b.BusVolume(mix_b.FindBus("SFX")) == 0.0f);
}

#if AETHER_TEST_HAS_SCRIPTING
AETHER_TEST(Player_LuauAudioStaysInItsOwnMixerAndSurvivesOtherGameClosing) {
    const auto id = assets::NewAssetGuid();
    const auto pak = MakeAudioPak(TestDir("ScopedLuauAudio"), true, false, false,
                                  {{"Scripts/Audio.luau", "Script", id, R"(
local Tone = {}
function Tone:OnStart()
    self.handle = Audio.Play2D("Audio/tone.acue")
    assert(type(self.handle) == "number")
end
function Tone:OnUpdate()
    if not self.stopped then
        assert(Audio.IsPlaying(self.handle))
        assert(Audio.Stop(self.handle))
        assert(not Audio.IsPlaying(self.handle))
        self.stopped = true
    else
        assert(Audio.PlaySound2D("Audio/tone.acue"))
    end
end
return Tone
)"}});
    GamePackage package;
    if (!package.Mount(pak.string())) { CHECK(false); return; }
    Game a(package);
    auto b = std::make_unique<Game>(package);
    if (!a.LoadStartupScene() || !b->LoadStartupScene()) { CHECK(false); return; }
    ScriptComponent script;
    script.script.guid = id;
    a.GetWorld().CreateEntity(IdComponent{NewEntityGuid()}, script);
    const auto b_handle = b->AudioSystem()->PlaySound2D("Audio/tone.acue");
    CHECK(b_handle != 0);
    a.BeginPlay();
    // Both mixers allocate the same first handle, but they are unrelated voices.
    CHECK(a.AudioSystem()->Player().IsPlaying(b_handle));
    CHECK(b->AudioSystem()->Player().IsPlaying(b_handle) && b->AudioSystem()->Player().ActiveCount() == 1);
    a.Tick(1.0f / 60.0f);
    CHECK(!a.AudioSystem()->Player().IsPlaying(b_handle));
    CHECK(b->AudioSystem()->Player().IsPlaying(b_handle));
    b.reset();
    a.Tick(1.0f / 60.0f);
    CHECK(a.AudioSystem()->Player().ActiveCount() == 1);
    CHECK(a.ScriptErrors().empty());
}
#endif

AETHER_TEST(Player_SequenceAudioFadeInAndFadeOutBoundAndUnbound) {
    for (bool bound : {false, true}) {
        const auto dir = TestDir(bound ? "BoundAudio" : "SequenceAudio");
        GamePackage package;
        CHECK(package.Mount(MakeAudioPak(dir, true, bound).string()));
        Game game(package);
        CHECK(game.LoadStartupScene());
        game.BeginPlay();
        for (int i = 0; i < 20; ++i) game.Tick(1.0f / 60);
        auto* system = game.AudioSystem();
        CHECK(system->Player().ActiveCount() == 1);
        CHECK(system->GetMixer().Meter(audio::kMasterBus).peak[0] > 0.1f);
        for (int i = 0; i < 60; ++i) game.Tick(1.0f / 60);
        CHECK(system->Player().ActiveCount() == 0);
        CHECK(system->GetMixer().VoiceCount() == 0);
        CHECK(system->Problems().empty());
        CHECK(game.Warnings().empty());
    }
}

AETHER_TEST(Player_InvalidCookedAudioReportsAWarning) {
    GamePackage package;
    CHECK(package.Mount(MakeAudioPak(TestDir("BadAudio"), false, false, true).string()));
    Game game(package);
    CHECK(game.LoadStartupScene());
    CHECK(game.Warnings().size() == 1 && game.Warnings().front().find("tone.wav") != std::string::npos);
    game.BeginPlay();
    game.Tick(1.0f / 60);
    CHECK(!game.AudioSystem()->Problems().empty());
}

AETHER_TEST(Player_CooksSoundCueAssetsAndPlaysWithoutSourceFiles) {
    const auto dir = TestDir("CookedAudio");
    ProjectPaths paths;
    std::string error;
    CHECK(CreateProject(dir, "Audio proof", &paths, &error));
    stdfs::create_directories(paths.content / "Audio");
    audio::SoundCue cue;
    cue.root = 1;
    audio::CueNode wave;
    wave.id = 1;
    wave.sound = "Audio/tone.wav";
    cue.nodes.push_back(wave);
    std::ofstream(paths.content / "Audio/tone.acue") << audio::SaveCue(cue);
    const auto samples = audio::EncodeWav(audio::GenerateTone(330, 0.5f));
    {
        std::ofstream output(paths.content / "Audio/tone.wav", std::ios::binary);
        output.write(reinterpret_cast<const char*>(samples.data()), static_cast<std::streamsize>(samples.size()));
    }
    AudioSource source;
    source.cue = "Audio/tone.acue";
    const json scene = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"components", {{"Transform", Transform3(0, 0, 0)}, {"AudioSource", reflect::ToJson(source)}}}}})}};
    stdfs::create_directories(paths.content / "Scenes");
    std::ofstream(paths.content / "Scenes/main.ascene") << scene.dump();
    ProjectSettings settings;
    CHECK(LoadProject(paths.file, settings, &error));
    settings.startup_scene = "Scenes/main.ascene";
    settings.always_cook = {"Audio/"}; // cue/wave strings are paths, not serialized GUID dependencies
    CHECK(SaveProject(paths.file, settings, &error));
    cook::CookOptions options;
    options.project_file = paths.file;
    options.output_dir = dir / "cooked";
    const auto cooked = cook::Cook(options);
    CHECK(cooked.ok);
    // This fixture owns Content; playback must use only the mounted pak.
    stdfs::remove_all(paths.content);
    GamePackage package;
    CHECK(package.Mount(cooked.pak_file.string()));
    CHECK(package.LoadManifest());
    const auto* asset = package.FindAsset("Audio/tone.acue");
    CHECK(asset != nullptr && asset->importer == "SoundCue");
    Game game(package);
    CHECK(game.LoadStartupScene());
    game.BeginPlay();
    game.Tick(1.0f / 60);
    CHECK(game.AudioSystem()->GetMixer().Meter(audio::kMasterBus).peak[0] > 0.1f);
    CHECK(game.Warnings().empty() && game.AudioSystem()->Problems().empty());
}

AETHER_TEST(Player_SceneReplacementKeepsCustomStagesAndRefreshesKitSystems) {
    const auto dir = TestDir("ReloadStages");
    GamePackage package;
    CHECK(package.Mount(MakePak(dir, "Game.apak").string()));
    Game game(package);
    CHECK(game.LoadStartupScene());
    int ticks = 0;
    SystemDesc custom;
    custom.name = "Proof.Custom";
    custom.phase = SystemPhase::LateUpdate;
    custom.run = [&](World&, const FrameContext&) { ++ticks; };
    CHECK(game.Systems().Add(std::move(custom)));
    for (int scene = 0; scene < 3; ++scene) {
        if (scene > 0) CHECK(game.LoadStartupScene());
        game.BeginPlay();
        for (int frame = 0; frame < 5; ++frame) game.Tick(1.0f / 60);
    }
    CHECK(ticks == 15);
    CHECK(game.ScriptErrors().empty() && game.BlueprintErrors().empty());
}

AETHER_TEST(Player_ParsesTheManifest) {
    GameManifest m;
    std::string error;
    CHECK(ParseGameManifest(Manifest("Scenes/start.ascene", "g", 30.0f).dump(), m, &error));
    CHECK(m.project == "Demo" && m.configuration == cook::BuildConfiguration::Development);
    CHECK(m.startup_scene == "Scenes/start.ascene" && m.fixed_timestep_hz == 30.0f && m.gravity.y < -9.0f);
    CHECK(m.assets.size() == 2 && m.assets[0].path == "Prefabs/crate.aprefab" && m.layers.size() == 1);

    CHECK(!ParseGameManifest("not json", m, &error) && error.find("isn't JSON") != std::string::npos);
    json bad = Manifest("s", "g");
    bad["$type"] = "Scene";
    CHECK(!ParseGameManifest(bad.dump(), m, &error) && error.find("cook manifest") != std::string::npos);
    bad = Manifest("s", "g");
    bad["configuration"] = "Fast";
    CHECK(!ParseGameManifest(bad.dump(), m, &error) && error.find("configuration") != std::string::npos);
    bad = Manifest("s", "g", 0.0f);
    CHECK(!ParseGameManifest(bad.dump(), m, &error) && error.find("timestep") != std::string::npos);
    bad = Manifest("s", "g");
    bad["assets"].push_back({{"path", "x"}});
    CHECK(!ParseGameManifest(bad.dump(), m, &error) && error.find("no GUID") != std::string::npos);
}

AETHER_TEST(Player_RunsTheStartupSceneFromAPak) {
    const stdfs::path dir = TestDir("Run");
    const stdfs::path pak = MakePak(dir, "Game.apak");
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error) && package.Manifest().project == "Demo");
    CHECK(package.FindAsset("Prefabs/crate.aprefab") != nullptr && package.FindAsset("Nope") == nullptr);
    CHECK(GamePackage::FindPaks(dir) == std::vector<std::string>{pak.string()});

    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    CHECK(game.SceneName() == "Scenes/start.ascene" && game.Warnings().empty());
    World& world = game.GetWorld();
    CHECK(!FindTagged(world, "Player").IsNull());
    // The crate prefab's entity came from the pak, at its prefab position.
    bool crate = false;
    world.ForEach<Transform>([&](const Transform& t) {
        crate |= std::fabs(t.position.x - 1) < 1e-4f && std::fabs(t.position.y - 2) < 1e-4f && std::fabs(t.position.z - 3) < 1e-4f;
    });
    CHECK(crate && game.Stats().prefab_instances == 1);

    // Lifecycle callbacks run in play; one second at 60 Hz is 60 fixed steps.
    int updates = 0, fixed = 0, started = 0;
    LifecycleCallbacks callbacks;
    callbacks.on_start = [&](Entity) { ++started; };
    callbacks.on_update = [&](Entity, f32) { ++updates; };
    callbacks.on_fixed_update = [&](Entity, f32) { ++fixed; };
    game.GetLifecycle().Register<Tags>(callbacks);
    game.BeginPlay();
    CHECK(game.IsPlaying() && started == 1);
    for (int i = 0; i < 60; ++i) game.Tick(1.0f / 60.0f);
    const GameStats s = game.Stats();
    CHECK(s.frames == 60 && s.fixed_steps == 60 && std::fabs(s.time - 1.0) < 1e-4);
    CHECK(updates == 60 && fixed == 60);
    game.EndPlay();
    CHECK(!game.IsPlaying());
}

// The frame-time report: warm-up frames are left out, percentiles are nearest-rank, and without GPU samples it says so.
AETHER_TEST(Player_FrameReportSummarisesTheFramesAfterTheWarmup) {
    player::FrameReport report(5);
    for (int i = 0; i < 5; ++i) report.AddFrame(500.0f); // warm-up: slow, and left out
    for (int i = 1; i <= 100; ++i) report.AddFrame(static_cast<f32>(i)); // 1..100 ms
    report.AddFrame(std::nanf("")); // not a measurement
    const player::FrameReport::Stats cpu = report.Cpu();
    CHECK(cpu.samples == 100);
    CHECK(std::fabs(cpu.average - 50.5f) < 1e-3f);
    CHECK(cpu.p50 == 50.0f && cpu.p95 == 95.0f && cpu.p99 == 99.0f && cpu.max == 100.0f);
    CHECK(report.Gpu().samples == 0);
    CHECK(report.Text().find("GPU time: not available") != std::string::npos);
    CHECK(report.Text().find("Frame time: 100 frames") != std::string::npos);

    for (int i = 0; i < 5; ++i) report.AddGpu(9.0f, 1.0f, 5.0f, 3.0f); // warm-up samples, left out
    report.AddGpu(4.0f, 1.0f, 2.0f, 1.0f);
    report.AddGpu(6.0f, 1.0f, 4.0f, 1.0f);
    CHECK(report.Gpu().samples == 2 && std::fabs(report.Gpu().average - 5.0f) < 1e-4f);
    CHECK(std::fabs(report.GpuScene() - 3.0f) < 1e-4f && std::fabs(report.GpuShadows() - 1.0f) < 1e-4f);
    CHECK(report.Text().find("GPU time: 2 samples") != std::string::npos);

    player::FrameReport none(10);
    none.AddFrame(1.0f);
    CHECK(none.Cpu().samples == 0);
    CHECK(none.Text().find("no frames measured") != std::string::npos);
}

// Camera shake: trauma adds up and is capped, the shake grows with its square and the camera is put back exactly as it was.
AETHER_TEST(Player_CameraShakeFollowsTheTraumaModelAndRestoresTheCamera) {
    player::CameraShake shake;
    CHECK(shake.Trauma() == 0.0f);
    shake.AddTrauma(-1.0f);
    shake.AddTrauma(std::nanf(""));
    CHECK(shake.Trauma() == 0.0f); // a negative or non-finite amount is ignored
    shake.AddTrauma(0.6f);
    shake.AddTrauma(0.9f);
    CHECK(shake.Trauma() == 1.0f); // capped
    const player::CameraShake::Pose full = shake.Evaluate();
    player::CameraShake half;
    half.AddTrauma(0.5f);
    const player::CameraShake::Pose small = half.Evaluate();
    // trauma squared: half the trauma is a quarter of the shake
    CHECK(std::fabs(full.offset.y) > 1e-4f);
    CHECK(std::fabs(small.offset.y - full.offset.y * 0.25f) < 1e-5f);
    CHECK(std::fabs(small.angles_degrees.z - full.angles_degrees.z * 0.25f) < 1e-5f);

    // On a camera: moved while there is trauma, put back exactly, and the trauma drains.
    World world;
    Transform at;
    at.position = Vec3(1.0f, 2.0f, 3.0f);
    const Entity camera = world.CreateEntity(at);
    player::CameraShake live;
    live.Apply(world, camera, 0.016f); // no trauma: nothing happens
    CHECK(world.GetComponent<Transform>(camera)->position.x == 1.0f);
    live.AddTrauma(1.0f);
    live.Apply(world, camera, 0.016f);
    const Transform shaken = *world.GetComponent<Transform>(camera);
    CHECK(shaken.position.x != 1.0f || shaken.position.y != 2.0f || shaken.position.z != 3.0f);
    CHECK(live.Trauma() < 1.0f);
    live.Restore(world);
    const Transform* back = world.GetComponent<Transform>(camera);
    CHECK(back->position.x == 1.0f && back->position.y == 2.0f && back->position.z == 3.0f);
    CHECK(back->rotation.w == 1.0f && back->rotation.x == 0.0f);
    live.Restore(world); // twice is harmless
    for (int i = 0; i < 200; ++i) live.Apply(world, camera, 0.016f), live.Restore(world);
    CHECK(live.Trauma() == 0.0f); // it drained away
}

// A script's Camera.Shake shakes the active camera, after the scripts have run.
AETHER_TEST(Player_ScriptsCanShakeTheCamera) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("Shake");
    const std::string guid = assets::ToString(assets::NewAssetGuid());
    ScriptComponent component;
    assets::AssetGuid parsed;
    CHECK(assets::ParseAssetGuid(guid, parsed));
    component.script.guid = parsed;
    const json scene = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({json::parse(R"({"components": {"Transform": {"$v": 2, "position": [0, 5, 10], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]}, "Camera": {"$v": 1, "far_plane": 100, "fov_degrees": 60, "near_plane": 0.1, "ortho_height": 10, "priority": 0, "projection": "Perspective"}}})"),
                                  {{"components", {{"ScriptComponent", reflect::ToJson(component)}}}}})}};
    const char* script =
        "local S = {}\n"
        "function S:OnUpdate(dt)\n"
        "  self.n = (self.n or 0) + 1\n"
        "  if self.n == 2 then Camera.Shake(1) end\n"
        "end\n"
        "return S\n";
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", guid}, {"path", "Scripts/Shake.luau"}, {"importer", "Script"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/Scripts/Shake.luau", std::string(script)));
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    const auto camera_y = [&]() {
        f32 y = 0;
        game.GetWorld().ForEach<Camera, Transform>([&](Camera&, Transform& t) { y = t.position.y; });
        return y;
    };
    game.Tick(1.0f / 60.0f);
    CHECK(camera_y() == 5.0f); // not asked yet
    game.Tick(1.0f / 60.0f);   // the script asks: this frame is shaken
    CHECK(camera_y() != 5.0f);
    CHECK(game.Shake().Trauma() > 0.0f);
    CHECK(game.ScriptErrors().empty());
    for (int i = 0; i < 400; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.Shake().Trauma() == 0.0f);
    CHECK(camera_y() == 5.0f); // drained away, and the camera is back where the scene put it
}

#if AETHER_KIT_QUESTS
// A scene change keeps an entity's quests: the next scene's entity with the same GUID gets the quest log of the one being left, objectives' progress
// included; an entity with no GUID, or with no counterpart in the next scene, is not carried.
AETHER_TEST(Player_QuestLogsFollowTheirEntityThroughASceneChange) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("QuestCarry");
    const std::string player_guid = "00000000-0000-4000-8000-0000000000a1";
    quest::QuestLog log;
    quest::QuestState state;
    state.name = "Rescue";
    state.state = quest::kActive;
    state.objectives.push_back({"find", 2, false});
    log.quests.push_back(state);
    const json log_json = reflect::ToJson(log);
    const std::string script_guid = assets::ToString(assets::NewAssetGuid());
    ScriptComponent component;
    assets::AssetGuid parsed;
    CHECK(assets::ParseAssetGuid(script_guid, parsed));
    component.script.guid = parsed;
    const json a = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"guid", player_guid}, {"components", {{"QuestLog", log_json}}}},
                                  {{"components", {{"QuestLog", log_json}}}}, // no GUID: nothing to match it by
                                  {{"components", {{"ScriptComponent", reflect::ToJson(component)}}}}})}};
    const json b = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"guid", player_guid}, {"components", {{"Transform", {{"$v", 2}, {"position", {1, 2, 3}}, {"rotation", {0, 0, 0, 1}}, {"scale", {1, 1, 1}}}}}}},
                                  {{"guid", "00000000-0000-4000-8000-0000000000b2"}, {"components", {{"Transform", {{"$v", 2}, {"position", {4, 5, 6}}, {"rotation", {0, 0, 0, 1}}, {"scale", {1, 1, 1}}}}}}}})}};
    const char* script =
        "local S = {}\n"
        "function S:OnUpdate(dt)\n"
        "  if not self.asked then self.asked = true; Scene.Load('Scenes/b.ascene') end\n"
        "end\n"
        "return S\n";
    json manifest = Manifest("Scenes/a.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/a.ascene"}, {"importer", "Scene"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/b.ascene"}, {"importer", "Scene"}},
                                      {{"guid", script_guid}, {"path", "Scripts/Swap.luau"}, {"importer", "Script"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/a.ascene", a.dump()));
    CHECK(writer.Add("Content/Scenes/b.ascene", b.dump()));
    CHECK(writer.Add("Content/Scripts/Swap.luau", std::string(script)));
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/b.ascene");
    CHECK(game.ScriptErrors().empty());
    usize with_log = 0;
    const quest::QuestLog* carried = nullptr;
    game.GetWorld().ForEach<IdComponent, quest::QuestLog>([&](IdComponent& id, quest::QuestLog& l) {
        ++with_log;
        if (aether::ToString(id.guid) == player_guid) carried = &l; // it is the player's, not just any log
    });
    CHECK(with_log == 1); // the player's; the GUID-less one stayed behind, and the other entity of the new scene had no counterpart
    if (carried != nullptr && !carried->quests.empty()) {
        CHECK(carried->quests[0].name == "Rescue" && carried->quests[0].state == quest::kActive);
        CHECK(!carried->quests[0].objectives.empty() && carried->quests[0].objectives[0].progress == 2);
    } else {
        CHECK(false);
    }
}
#endif

#ifdef AETHER_TEST_HAS_INVENTORY
// A scene change keeps an entity's pack: the next scene's entity with the same GUID gets the inventory of the one being left (items, capacity); an
// entity with no GUID is left behind, and an entity of the new scene with no counterpart keeps the inventory its own scene gave it.
AETHER_TEST(Player_InventoriesFollowTheirEntityThroughASceneChange) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("InventoryCarry");
    const std::string player_guid = "00000000-0000-4000-8000-0000000000a1";
    const std::string chest_guid = "00000000-0000-4000-8000-0000000000c3";
    inv::Inventory pack;
    pack.capacity = 7;
    pack.Normalize();
    pack.slots[0] = {"Scrap", 3};
    inv::Inventory chest;
    chest.capacity = 3;
    chest.Normalize();
    chest.slots[0] = {"Relic", 1};
    const std::string script_guid = assets::ToString(assets::NewAssetGuid());
    ScriptComponent component;
    assets::AssetGuid parsed;
    CHECK(assets::ParseAssetGuid(script_guid, parsed));
    component.script.guid = parsed;
    const json a = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"guid", player_guid}, {"components", {{"Inventory", reflect::ToJson(pack)}}}},
                                  {{"components", {{"Inventory", reflect::ToJson(pack)}}}}, // no GUID: nothing to match it by
                                  {{"components", {{"ScriptComponent", reflect::ToJson(component)}}}}})}};
    const json b = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"guid", player_guid}, {"components", {{"Transform", {{"$v", 2}, {"position", {1, 2, 3}}, {"rotation", {0, 0, 0, 1}}, {"scale", {1, 1, 1}}}}}}},
                                  {{"guid", chest_guid}, {"components", {{"Inventory", reflect::ToJson(chest)}}}}})}};
    const char* script =
        "local S = {}\n"
        "function S:OnUpdate(dt)\n"
        "  if not self.asked then self.asked = true; Scene.Load('Scenes/b.ascene') end\n"
        "end\n"
        "return S\n";
    json manifest = Manifest("Scenes/a.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/a.ascene"}, {"importer", "Scene"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/b.ascene"}, {"importer", "Scene"}},
                                      {{"guid", script_guid}, {"path", "Scripts/Swap.luau"}, {"importer", "Script"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/a.ascene", a.dump()));
    CHECK(writer.Add("Content/Scenes/b.ascene", b.dump()));
    CHECK(writer.Add("Content/Scripts/Swap.luau", std::string(script)));
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/b.ascene");
    CHECK(game.ScriptErrors().empty());
    usize with_pack = 0;
    const inv::Inventory* carried = nullptr;
    const inv::Inventory* kept = nullptr;
    game.GetWorld().ForEach<IdComponent, inv::Inventory>([&](IdComponent& id, inv::Inventory& p) {
        ++with_pack;
        if (aether::ToString(id.guid) == player_guid) carried = &p;
        if (aether::ToString(id.guid) == chest_guid) kept = &p;
    });
    CHECK(with_pack == 2); // the player's, carried over, and the chest's own; the GUID-less one stayed behind
    if (carried != nullptr && kept != nullptr && !carried->slots.empty() && !kept->slots.empty()) {
        CHECK(carried->capacity == 7 && carried->slots[0].item == "Scrap" && carried->slots[0].count == 3);
        CHECK(kept->capacity == 3 && kept->slots[0].item == "Relic"); // not overwritten by the pack of another entity
    } else {
        CHECK(false);
    }
}
#endif

AETHER_TEST(Player_RejectsMalformedSceneWithoutEndingPlay) {
    const stdfs::path pak = TestDir("RejectSceneLoad") / "Game.apak";
    const json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", json::array({
        {{"components", {{"EntityName", {{"$v", 1}, {"value", "Still here"}}}}}}})}};
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", Manifest("Scenes/start.ascene", "unused").dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/Scenes/broken-json.ascene", std::string("{ incomplete")));
    CHECK(writer.Add("Content/Scenes/broken-binary.ascene", std::string("AESC")));
    CHECK(writer.Write(pak.string()));

    GamePackage package;
    std::string error;
    if (!package.Mount(pak.string(), 0, &error)) { CHECK(false); return; }
    Game game(package);
    if (!game.LoadStartupScene(&error)) { CHECK(false); return; }
    game.BeginPlay();
    game.Tick(1.0f / 60.0f);
    World& original = game.GetWorld();
    const auto* physics = game.Physics2D();
    CHECK(physics != nullptr && original.EntityCount() == 1);

    for (const char* path : {"Scenes/broken-json.ascene", "Scenes/broken-binary.ascene"}) {
        CHECK(!game.LoadScene(path, &error));
        CHECK(error.find(path) != std::string::npos);
        CHECK(game.SceneName() == "Scenes/start.ascene");
        CHECK(&game.GetWorld() == &original);
        CHECK(game.GetWorld().EntityCount() == 1);
        CHECK(game.IsPlaying());
        CHECK(game.Physics2D() != nullptr && game.Physics2D() == physics);
        if (game.IsPlaying()) {
            const auto before = game.Stats().frames;
            game.Tick(1.0f / 60.0f);
            CHECK(game.Stats().frames == before + 1);
        }
    }
}

AETHER_TEST(Player_AnExplicitSceneLoadSupersedesAQueuedTransition) {
    const stdfs::path pak = TestDir("ReplaceQueuedSceneLoad") / "Game.apak";
    const std::string scene = R"({"$type":"Scene","$version":1,"entities":[]})";
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", Manifest("Scenes/start.ascene", "unused").dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene));
    CHECK(writer.Add("Content/Scenes/queued.ascene", scene));
    CHECK(writer.Add("Content/Scenes/explicit.ascene", scene));
    CHECK(writer.Add("Content/Scenes/broken.ascene", std::string("{ incomplete")));
    CHECK(writer.Write(pak.string()));

    GamePackage package;
    std::string error;
    if (!package.Mount(pak.string(), 0, &error)) { CHECK(false); return; }
    Game game(package);
    if (!game.LoadStartupScene(&error)) { CHECK(false); return; }
    game.BeginPlay();

    CHECK(game.RequestScene("Scenes/queued.ascene"));
    CHECK(game.LoadScene("Scenes/explicit.ascene", &error));
    game.BeginPlay();
    game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/explicit.ascene");
    CHECK(game.IsPlaying());

    // A rejected replacement does not supersede the pending transition.
    CHECK(game.RequestScene("Scenes/queued.ascene"));
    CHECK(!game.LoadScene("Scenes/broken.ascene", &error));
    game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/queued.ascene");
    CHECK(game.IsPlaying());
}

// A script can move the game to another scene (a door, a fast-travel point): Scene.Load asks, the game swaps at the start of the next frame, the new
// scene's scripts run, and a scene that is missing or does not parse leaves the current one running.
AETHER_TEST(Player_ScriptsCanLoadAnotherScene) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("SceneLoad");
    const auto script_component = [](const std::string& guid) {
        ScriptComponent component;
        assets::AssetGuid parsed;
        assets::ParseAssetGuid(guid, parsed);
        component.script.guid = parsed;
        return component;
    };
    const std::string door_guid = assets::ToString(assets::NewAssetGuid());
    const std::string mover_guid = assets::ToString(assets::NewAssetGuid());
    const json start = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"components", {{"ScriptComponent", reflect::ToJson(script_component(door_guid))}}}}})}};
    json inside = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"components", {{"ScriptComponent", reflect::ToJson(script_component(mover_guid))}}}}})}};
#if AETHER_TEST_PLAYER_PHYSICS
    inside["entities"].push_back(json::parse(R"({"components": {"Transform": {"$v": 2, "position": [5, 1, -3], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]}, "EntityName": {"$v": 1, "value": "Landing"}}})"));
    inside["entities"].push_back(json::parse(R"({"components": {"Transform": {"$v": 2, "position": [0, 0, 0], "rotation": [0, 0, 0, 1], "scale": [1, 1, 1]}, "CharacterMovement": {"$v": 1}}})"));
#endif
    const char* door =
        "local Door = {}\n"
        "function Door:OnUpdate(dt)\n"
        "  self.t = (self.t or 0) + dt\n"
        "  if self.t > 0.1 and not self.asked then\n"
        "    self.asked = true\n"
        "    Door.missing = Scene.Load('Scenes/nope.ascene')\n"
        "    Door.ok = Scene.Load('Scenes/inside.ascene', 'Landing')\n"
        "    Door.current = Scene.Current()\n"
        "  end\n"
        "end\n"
        "return Door\n";
    const char* mover = "local M = {}\nfunction M:OnUpdate(dt) Scene.Ticks = (Scene.Ticks or 0) + 1 end\nreturn M\n";
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/inside.ascene"}, {"importer", "Scene"}},
                                      {{"guid", door_guid}, {"path", "Scripts/Door.luau"}, {"importer", "Script"}},
                                      {{"guid", mover_guid}, {"path", "Scripts/Mover.luau"}, {"importer", "Script"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", start.dump()));
    CHECK(writer.Add("Content/Scenes/inside.ascene", inside.dump()));
    CHECK(writer.Add("Content/Scripts/Door.luau", std::string(door)));
    CHECK(writer.Add("Content/Scripts/Mover.luau", std::string(mover)));
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));

    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    CHECK(!game.RequestScene("Scenes/nope.ascene")); // not in the package: refused at once, nothing changes
    game.BeginPlay();
    for (int i = 0; i < 3; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/start.ascene"); // not yet asked (0.1 s has not passed)
    for (int i = 0; i < 12; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/inside.ascene");
    CHECK(game.IsPlaying());
#if AETHER_TEST_PLAYER_PHYSICS
    // The character stands where the spawn entity is.
    bool placed = false;
    game.GetWorld().ForEach<CharacterMovement, Transform>([&](CharacterMovement&, Transform& t) { placed = std::fabs(t.position.x - 5.0f) < 1e-3f && std::fabs(t.position.z + 3.0f) < 1e-3f; });
    CHECK(placed);
#endif
    for (int i = 0; i < 5; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.ScriptErrors().empty());
#if AETHER_TEST_PLAYER_PHYSICS
    CHECK(game.Warnings().empty());
#else
    CHECK(game.Warnings().size() == 1 &&
          game.Warnings().front().find("character placement requires a physics-enabled build") != std::string::npos);
#endif

    // A scene that is in the package but does not parse leaves the current one running, with a warning.
    pak::PakWriter bad;
    manifest["assets"].push_back({{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/broken.ascene"}, {"importer", "Scene"}});
    CHECK(bad.Add("Manifest.json", manifest.dump()));
    CHECK(bad.Add("Content/Scenes/start.ascene", start.dump()));
    CHECK(bad.Add("Content/Scenes/inside.ascene", inside.dump()));
    CHECK(bad.Add("Content/Scenes/broken.ascene", std::string("this is not a scene")));
    CHECK(bad.Add("Content/Scripts/Door.luau", std::string(door)));
    CHECK(bad.Add("Content/Scripts/Mover.luau", std::string(mover)));
    const stdfs::path bad_pak = dir / "Bad.apak";
    CHECK(bad.Write(bad_pak.string()));
    GamePackage bad_package;
    CHECK(bad_package.Mount(bad_pak.string(), 0, &error));
    CHECK(bad_package.LoadManifest(&error));
    Game bad_game(bad_package);
    CHECK(bad_game.LoadStartupScene(&error));
    bad_game.BeginPlay();
    CHECK(bad_game.RequestScene("Scenes/broken.ascene"));
    bad_game.Tick(1.0f / 60.0f);
    CHECK(bad_game.SceneName() == "Scenes/start.ascene");
    CHECK(!bad_game.Warnings().empty());
    CHECK(bad_game.IsPlaying());
}

// A game with its own UI: a WidgetComponent shows a layout from the pak, a script changes it by widget name (the Luau UI table), and the
// player's viewport holds it for the renderer to draw.
AETHER_TEST(Player_ShowsADataDrivenUiThatScriptsChange) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("Ui");
    auto root = std::make_unique<ui::Canvas>();
    root->name = "Hud";
    root->Add<ui::Text>("Score 0")->name = "Score";
    root->Add<ui::ProgressBar>()->name = "Health";
    root->Add<ui::Text>("secret")->name = "Secret";
    root->Add<ui::Button>()->name = "Play";
    root->FindAs<ui::Button>("Play")->Add<ui::Text>("Play");
    root->Add<ui::Text>("idle")->name = "Status";
    auto* icon = root->Add<ui::Image>();
    icon->brush.kind = ui::Brush::Kind::Image;
    icon->brush.image = "UI/icon.png";
    icon->desired_size = {32, 32};
    const std::string layout = ui::SaveLayout(*root);
    const std::string script_guid = assets::ToString(assets::NewAssetGuid());
    const char* script =
        "local Hud = {}\n"
        "function Hud:OnUpdate(dt)\n"
        "  self.t = (self.t or 0) + dt\n"
        "  UI.SetText('Score', 'Score ' .. math.floor(self.t * 10))\n"
        "  UI.SetValue('Health', 0.25)\n"
        "  UI.SetVisible('Secret', false)\n"
        "  Hud.found, Hud.missing = UI.Exists('Score'), UI.SetText('Nope', 'x')\n"
        "  if UI.WasClicked('Play') then UI.SetText('Status', 'clicked') end\n"
        "end\n"
        "return Hud\n";
    ScriptComponent component;
    assets::AssetGuid parsed;
    CHECK(assets::ParseAssetGuid(script_guid, parsed));
    component.script.guid = parsed;
    const json scene = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"components", {{"WidgetComponent", {{"layout", "UI/Hud.aui"}, {"z", 0}, {"visible", true}}}}}},
                                  {{"components", {{"ScriptComponent", reflect::ToJson(component)}}}}})}};
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", script_guid}, {"path", "Scripts/Hud.luau"}, {"importer", "Script"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "UI/Hud.aui"}, {"importer", "Test"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/Scripts/Hud.luau", std::string(script)));
    CHECK(writer.Add("Content/UI/Hud.aui", layout));
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));

    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    CHECK(game.Ui() != nullptr && game.Ui()->LayerCount() == 0); // shown on the first frame
    game.BeginPlay();
    for (int i = 0; i < 12; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.ScriptErrors().empty() && game.Warnings().empty());
    ui::Viewport* viewport = game.Ui();
    CHECK(viewport->LayerCount() == 1);
    auto* score = dynamic_cast<ui::Text*>(viewport->Find("Score"));
    CHECK(score != nullptr && score->text != "Score 0" && score->text.rfind("Score ", 0) == 0);
    auto* health = dynamic_cast<ui::ProgressBar*>(viewport->Find("Health"));
    CHECK(health != nullptr && std::fabs(health->percent - 0.25f) < 1e-4f);
    CHECK(viewport->Find("Secret")->visibility == ui::Visibility::Collapsed);
    // The first draw: layout and paint produce quads for the visible widgets.
    ui::BuiltinFont font;
    viewport->SetSize({1280, 720});
    viewport->Layout(font);
    const ui::DrawList painted = viewport->Paint(font);
    CHECK(!painted.quads.empty());
    // The icon's quad names its image by id; the game maps it back to the layout's path.
    bool icon_found = false;
    for (const ui::DrawQuad& quad : painted.quads) icon_found = icon_found || (quad.texture != 0 && game.UiImagePath(quad.texture) == "UI/icon.png");
    CHECK(icon_found && game.UiImagePath(0).empty() && game.UiImagePath(99).empty());
    // The keys drive it: Tab focuses the button, Enter presses it, and the script sees the click on a later frame.
    const auto tap = [&](input::Key key) {
        game.Input().SetButton(key, true);
        game.Tick(1.0f / 60.0f);
        game.Input().SetButton(key, false);
        game.Tick(1.0f / 60.0f);
    };
    tap(input::Key::Tab);
    tap(input::Key::Enter);
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60.0f);
    auto* status = dynamic_cast<ui::Text*>(viewport->Find("Status"));
    CHECK(status != nullptr && status->text == "clicked");
    CHECK(game.ScriptErrors().empty());
    game.EndPlay();
}

AETHER_TEST(Player_LuauMenusUseTheirOwnGameWidgetsAndEvents) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("UiOwners");
    ui::Canvas root;
    auto* play = root.Add<ui::Button>();
    play->name = "Play";
    play->slot.anchors = ui::Anchors::Point(0, 0);
    play->slot.position = {100, 100};
    play->slot.size = {200, 80};
    play->Add<ui::Text>("Play");
    auto* ready = root.Add<ui::Toggle>();
    ready->name = "Ready";
    ready->slot.anchors = ui::Anchors::Point(0, 0);
    ready->slot.position = {400, 100};
    ready->slot.size = {200, 80};
    root.Add<ui::Text>("idle")->name = "Status";
    root.Add<ui::Text>("none")->name = "Click";
    root.Add<ui::Text>("none")->name = "Change";
    const std::string layout = ui::SaveLayout(root);
    const assets::AssetGuid script_id = assets::NewAssetGuid();
    ScriptComponent component;
    component.script.guid = script_id;
    const json scene = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"components", {{"WidgetComponent", {{"layout", "UI/Hud.aui"}, {"z", 0}, {"visible", true}}}}}},
                                  {{"components", {{"ScriptComponent", reflect::ToJson(component)}}}}})}};
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", assets::ToString(script_id)}, {"path", "Scripts/Hud.luau"}, {"importer", "Script"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "UI/Hud.aui"}, {"importer", "Test"}}});
    const auto mount = [&](GamePackage& package, const std::string& id) {
        const std::string script = "local id = '" + id + "'\n" + R"(
            local Hud = {}
            function Hud:OnUpdate(dt)
                if not UI.Exists('Status') then return end
                self.tick = (self.tick or 0) + 1
                UI.SetText('Status', id .. self.tick)
                assert(UI.GetText('Status') == id .. self.tick)
                if UI.WasClicked('Play') then UI.SetText('Click', id) end
                local changed = UI.ValueChanged('Ready')
                if changed ~= nil then UI.SetText('Change', id .. changed) end
            end
            return Hud
        )";
        pak::PakWriter writer;
        CHECK(writer.Add("Manifest.json", manifest.dump()));
        CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
        CHECK(writer.Add("Content/Scripts/Hud.luau", script));
        CHECK(writer.Add("Content/UI/Hud.aui", layout));
        const stdfs::path pak = dir / (id + ".apak");
        CHECK(writer.Write(pak.string()));
        std::string error;
        CHECK(package.Mount(pak.string(), 0, &error) && package.LoadManifest(&error));
    };
    const auto start = [](Game& game) {
        std::string error;
        CHECK(game.LoadStartupScene(&error));
        game.BeginPlay();
        CHECK(game.Ui() != nullptr);
        if (game.Ui() == nullptr) return;
        game.Ui()->scale_settings.rule = ui::ScaleSettings::Rule::None;
        game.Ui()->SetSize({1280, 720});
        for (int i = 0; i < 6; ++i) game.Tick(1.0f / 60.0f);
        CHECK(game.Ui()->LayerCount() == 1);
    };
    const auto read = [](Game& game, const char* name) {
        const auto* label = game.Ui() != nullptr ? dynamic_cast<const ui::Text*>(game.Ui()->Find(name)) : nullptr;
        CHECK(label != nullptr);
        return label != nullptr ? label->text : std::string{};
    };
    const auto click = [](Game& game, f32 x) {
        auto& in = game.Input();
        constexpr f32 y = 130;
        in.SetPointer(0, x, y, true, true);
        in.SetButton(input::Key::MouseLeft, true);
        game.Tick(1.0f / 60.0f);
        in.SetPointer(0, x, y, false, true);
        in.SetButton(input::Key::MouseLeft, false);
        game.Tick(1.0f / 60.0f); // the release queues an event for scripts next frame
    };
    GamePackage package_a, package_b;
    mount(package_a, "A");
    mount(package_b, "B");
    Game a(package_a);
    start(a);
    auto b = std::make_unique<Game>(package_b);
    start(*b);

    const auto old_a = read(a, "Status");
    const auto old_b = read(*b, "Status");
    a.Tick(1.0f / 60.0f);
    CHECK(read(a, "Status").starts_with("A") && read(a, "Status") != old_a);
    CHECK(read(*b, "Status") == old_b);

    // Poll A before B consumes its own event: cross-game delivery would run A's script.
    click(*b, 150);
    a.Tick(1.0f / 60.0f);
    CHECK(read(a, "Click") == "none" && read(*b, "Click") == "none");
    b->Tick(1.0f / 60.0f);
    CHECK(read(*b, "Click") == "B");
    click(*b, 450);
    a.Tick(1.0f / 60.0f);
    CHECK(read(a, "Change") == "none" && read(*b, "Change") == "none");
    b->Tick(1.0f / 60.0f);
    CHECK(read(*b, "Change") == "B1");
    click(a, 150);
    a.Tick(1.0f / 60.0f);
    CHECK(read(a, "Click") == "A" && read(*b, "Click") == "B");
    CHECK(b->ScriptErrors().empty());
    b->EndPlay();
    b.reset();

    const auto before_close = read(a, "Status");
    click(a, 450);
    a.Tick(1.0f / 60.0f);
    CHECK(read(a, "Status").starts_with("A") && read(a, "Status") != before_close);
    CHECK(read(a, "Change") == "A1" && a.ScriptErrors().empty());
    a.EndPlay();
}

// On-screen controls: the pointers (the mouse, each finger) press the UI's buttons and drag a virtual stick, a press the UI takes is hidden
// from gameplay, and a button or stick writes the keys it names so the game's actions follow.
AETHER_TEST(Player_PointersDriveTheUiAndVirtualControls) {
    if (!Game::HasScripting()) return;
    const stdfs::path dir = TestDir("UiPointers");
    auto root = std::make_unique<ui::Canvas>();
    root->name = "Hud";
    auto* controls = root->Add<ui::Canvas>();
    controls->name = "TouchControls";
    controls->slot.anchors = ui::Anchors::Stretch();
    auto* play = controls->Add<ui::Button>();
    play->name = "Play";
    play->hold_key = "GamepadA";
    play->slot.anchors = ui::Anchors::Point(0, 0);
    play->slot.position = {100, 100};
    play->slot.size = {200, 80};
    play->Add<ui::Text>("Play");
    auto* stick = controls->Add<ui::VirtualStick>();
    stick->name = "Stick";
    stick->radius = 60.0f;
    stick->slot.anchors = ui::Anchors::Point(0, 0);
    stick->slot.position = {400, 100};
    stick->slot.size = {200, 200};
    auto* scroll = root->Add<ui::ScrollBox>();
    scroll->name = "Log";
    scroll->slot.anchors = ui::Anchors::Point(0, 0);
    scroll->slot.position = {620, 210};
    scroll->slot.size = {200, 100};
    auto* rows = scroll->Add<ui::Canvas>();
    for (int i = 0; i < 6; ++i) {
        auto* row = rows->Add<ui::Button>();
        row->name = "LogRow" + std::to_string(i);
        row->slot.position = {4, i * scroll->wheel_step};
        row->slot.size = {180, 34};
        row->Add<ui::Text>(row->name);
    }
    for (int i = 0; i < 2; ++i) {
        auto* field = root->Add<ui::TextInput>();
        field->name = "Entry" + std::to_string(i);
        field->slot.position = {100.0f + i * 230.0f, 410.0f};
        field->slot.size = {200, 50};
    }
    root->Add<ui::Text>("idle")->name = "Status";
    const std::string layout = ui::SaveLayout(*root);
    const std::string script_guid = assets::ToString(assets::NewAssetGuid());
    const char* script =
        "local Hud = {}\n"
        "function Hud:OnUpdate(dt)\n"
        "  if UI.WasClicked('Play') then UI.SetText('Status', 'clicked') end\n"
        "end\n"
        "return Hud\n";
    ScriptComponent component;
    assets::AssetGuid parsed;
    CHECK(assets::ParseAssetGuid(script_guid, parsed));
    component.script.guid = parsed;
    const json scene = {{"$type", "Scene"}, {"$version", 1},
        {"entities", json::array({{{"components", {{"WidgetComponent", {{"layout", "UI/Hud.aui"}, {"z", 0}, {"visible", true}}}}}},
                                  {{"components", {{"ScriptComponent", reflect::ToJson(component)}}}}})}};
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", script_guid}, {"path", "Scripts/Hud.luau"}, {"importer", "Script"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "UI/Hud.aui"}, {"importer", "Test"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", scene.dump()));
    CHECK(writer.Add("Content/Scripts/Hud.luau", std::string(script)));
    CHECK(writer.Add("Content/UI/Hud.aui", layout));
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));

    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    for (int i = 0; i < 6; ++i) game.Tick(1.0f / 60.0f); // the layout appears on the first frame
    ui::Viewport* viewport = game.Ui();
    CHECK(viewport != nullptr && viewport->LayerCount() == 1);
    viewport->scale_settings.rule = ui::ScaleSettings::Rule::None; // one layout unit per pixel
    viewport->SetSize({1280, 720});
    ui::BuiltinFont font;
    viewport->Layout(font);
    CHECK(dynamic_cast<ui::Button*>(viewport->Find("Play"))->Geometry().w == 200.0f);

    using input::Key;
    input::InputState& in = game.Input();
    // A press on empty space is for gameplay; the UI leaves the mouse button alone.
    in.SetPointer(0, 900, 600, true, true);
    in.SetButton(Key::MouseLeft, true);
    game.Tick(1.0f / 60.0f);
    CHECK(in.IsDown(Key::MouseLeft) && !in.IsDown(Key::GamepadA));
    in.SetPointer(0, 900, 600, false, true);
    in.SetButton(Key::MouseLeft, false);
    game.Tick(1.0f / 60.0f);

    // A press on the button is the UI's: the button holds the pad's A, gameplay does not see the mouse button, and the release clicks.
    in.SetPointer(0, 150, 130, false, true);
    game.Tick(1.0f / 60.0f); // hover
    in.SetPointer(0, 150, 130, true, true);
    in.SetButton(Key::MouseLeft, true);
    game.Tick(1.0f / 60.0f);
    CHECK(dynamic_cast<ui::Button*>(viewport->Find("Play"))->IsPressed());
    CHECK(in.IsDown(Key::GamepadA) && !in.IsDown(Key::MouseLeft));
    // Virtual A is for gameplay. It must not feed back into the UI as
    // Accept and click this button before its pointer is released.
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60.0f);
    auto* status = dynamic_cast<ui::Text*>(viewport->Find("Status"));
    CHECK(status != nullptr && status->text == "idle");
    in.SetPointer(0, 150, 130, false, true);
    in.SetButton(Key::MouseLeft, false);
    game.Tick(1.0f / 60.0f);
    CHECK(!in.IsDown(Key::GamepadA)); // released with the button
    for (int i = 0; i < 4; ++i) game.Tick(1.0f / 60.0f);
    CHECK(status != nullptr && status->text == "clicked");

    // A finger on the stick: dragging 30 pixels right of where it landed is half of the stick's 60 pixel reach.
    const auto touch = [&](WindowEventType type, bool down, f32 x, f32 y) {
        WindowEvent e;
        e.type = type, e.pointer = 5, e.down = down, e.x = x, e.y = y;
        const WindowEvent events[] = {e};
        ApplyWindowEvents(events, in);
    };
    touch(WindowEventType::Touch, true, 500, 200);
    game.Tick(1.0f / 60.0f);
    CHECK(!in.IsDown(Key::MouseLeft)); // the first finger is the left button, and the stick took it
    touch(WindowEventType::TouchMove, true, 530, 200);
    game.Tick(1.0f / 60.0f);
    CHECK(std::fabs(in.Value(Key::GamepadLeftStickX) - 0.5f) < 1e-3f && std::fabs(in.Value(Key::GamepadLeftStickY)) < 1e-3f);
    touch(WindowEventType::TouchMove, true, 500, 100); // far above: clamped to full deflection, up is negative
    game.Tick(1.0f / 60.0f);
    CHECK(std::fabs(in.Value(Key::GamepadLeftStickY) + 1.0f) < 1e-3f && std::fabs(in.Value(Key::GamepadLeftStickX)) < 1e-3f);
    touch(WindowEventType::Touch, false, 500, 100);
    game.Tick(1.0f / 60.0f);
    CHECK(in.Value(Key::GamepadLeftStickX) == 0.0f && in.Value(Key::GamepadLeftStickY) == 0.0f);

    // Drawn at three quarters of the window's size (a quality preset's resolution scale), the button that is at 150, 130 in the UI is at 200, 173
    // in window pixels: the host's scale makes that press hit it.
    game.SetUiPointerScale(0.75f, 0.75f);
    in.SetPointer(0, 200, 173, false, true);
    game.Tick(1.0f / 60.0f);
    in.SetPointer(0, 200, 173, true, true);
    in.SetButton(Key::MouseLeft, true);
    game.Tick(1.0f / 60.0f);
    CHECK(dynamic_cast<ui::Button*>(viewport->Find("Play"))->IsPressed() && in.IsDown(Key::GamepadA));
    in.SetPointer(0, 200, 173, false, true);
    in.SetButton(Key::MouseLeft, false);
    game.Tick(1.0f / 60.0f);

    // Alt-tabbing during a press cancels it. Regaining focus and moving
    // over the same button before the next tick must not turn it into a click.
    game.SetUiPointerScale(1.0f, 1.0f);
    auto* live_button = dynamic_cast<ui::Button*>(viewport->Find("Play"));
    live_button->hold_key = "GamepadX"; // A is also the UI Accept key.
    int clicks = 0;
    live_button->on_clicked = [&] { ++clicks; };
    const WindowEvent move{.type = WindowEventType::MouseMove, .x = 150, .y = 130};
    const WindowEvent press{.type = WindowEventType::Key, .key = Key::MouseLeft, .down = true};
    const WindowEvent release{.type = WindowEventType::Key, .key = Key::MouseLeft, .down = false};
    const WindowEvent lost{.type = WindowEventType::Focus, .down = false};
    const WindowEvent gained{.type = WindowEventType::Focus, .down = true};
    const WindowEvent down[] = {move, press};
    ApplyWindowEvents(down, in);
    game.Tick(1.0f / 60.0f);
    CHECK(live_button->IsPressed() && in.IsDown(Key::GamepadX));
    const WindowEvent alt_tab[] = {lost, gained, move};
    ApplyWindowEvents(alt_tab, in);
    game.Tick(1.0f / 60.0f);
    CHECK(!live_button->IsPressed() && !in.IsDown(Key::GamepadX));
    CHECK(clicks == 0);

    ApplyWindowEvents(down, in);
    game.Tick(1.0f / 60.0f);
    ApplyWindowEvents(std::span{&release, 1}, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 1);

    // Collapsing the packaged HUD cancels a held touch stick and button
    // even if there is no new device sample on the frame that hides it.
    auto* touch_controls = viewport->Find("TouchControls");
    CHECK(touch_controls != nullptr);
    if (touch_controls == nullptr) return;
    touch(WindowEventType::Touch, true, 500, 200);
    game.Tick(1.0f / 60.0f);
    touch(WindowEventType::TouchMove, true, 530, 200);
    game.Tick(1.0f / 60.0f);
    CHECK(std::fabs(in.Value(Key::GamepadLeftStickX) - 0.5f) < 1e-3f);
    touch_controls->visibility = ui::Visibility::Collapsed;
    game.Tick(1.0f / 60.0f);
    CHECK(in.Value(Key::GamepadLeftStickX) == 0.0f && in.Value(Key::GamepadLeftStickY) == 0.0f);
    touch_controls->visibility = ui::Visibility::Visible;
    viewport->Layout(font);
    touch(WindowEventType::TouchMove, true, 550, 200);
    game.Tick(1.0f / 60.0f);
    CHECK(in.Value(Key::GamepadLeftStickX) == 0.0f && in.Value(Key::GamepadLeftStickY) == 0.0f);
    touch(WindowEventType::Touch, false, 550, 200);
    game.Tick(1.0f / 60.0f);

    ApplyWindowEvents(down, in);
    game.Tick(1.0f / 60.0f);
    CHECK(live_button->IsPressed() && in.IsDown(Key::GamepadX));
    touch_controls->visibility = ui::Visibility::Collapsed;
    game.Tick(1.0f / 60.0f);
    CHECK(!live_button->IsPressed() && !in.IsDown(Key::GamepadX) && clicks == 1);
    touch_controls->visibility = ui::Visibility::Visible;
    viewport->Layout(font);
    game.Tick(1.0f / 60.0f);
    CHECK(!live_button->IsPressed() && !in.IsDown(Key::GamepadX));
    ApplyWindowEvents(std::span{&release, 1}, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 1);

    // The window may deliver a complete gesture between simulation ticks.
    // Keep the original positions and releases, even when the final state is up.
    const WindowEvent away{.type = WindowEventType::MouseMove, .x = 900, .y = 600};
    const WindowEvent quick_mouse[] = {move, press, release, away};
    ApplyWindowEvents(quick_mouse, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 2 && !live_button->IsPressed() && !in.IsDown(Key::GamepadX) && !in.IsDown(Key::MouseLeft));
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 2); // do not replay after the frame has consumed the gesture

    const WindowEvent finger_down{.type = WindowEventType::Touch, .down = true, .x = 150, .y = 130, .pointer = 5};
    const WindowEvent finger_up{.type = WindowEventType::Touch, .x = 150, .y = 130, .pointer = 5};
    const WindowEvent quick_touch[] = {finger_down, finger_up, finger_down, finger_up}; // slot reused in the same batch
    ApplyWindowEvents(quick_touch, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 4 && !live_button->IsPressed() && !in.IsDown(Key::GamepadX) && !in.IsDown(Key::MouseLeft));

    const WindowEvent release_outside[] = {move, press, away, release, move};
    ApplyWindowEvents(release_outside, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 4 && !live_button->IsPressed());

    // Focus loss invalidates any earlier pending pointer input, but new
    // input immediately after regain still reaches the menu.
    const WindowEvent interrupted[] = {move, press, lost, gained, move, release};
    ApplyWindowEvents(interrupted, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 4 && !live_button->IsPressed() && !in.IsDown(Key::GamepadX));
    const WindowEvent regain_click[] = {lost, gained, move, press, release};
    ApplyWindowEvents(regain_click, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 5 && !live_button->IsPressed() && !in.IsDown(Key::GamepadX));

    const WindowEvent ui_then_gameplay[] = {move, press, release, away, press};
    ApplyWindowEvents(ui_then_gameplay, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 6 && !live_button->IsPressed() && in.IsDown(Key::MouseLeft));
    ApplyWindowEvents(std::span{&release, 1}, in);
    game.Tick(1.0f / 60.0f);
    CHECK(clicks == 6 && !in.IsDown(Key::MouseLeft));

    // The wheel hits and scrolls the UI at scaled pointer coordinates. It
    // reaches gameplay only when the hovered UI did not handle the wheel.
    input::InputMappingContext wheel_context;
    wheel_context.name = "WheelTest";
    wheel_context.bindings.push_back({.action = "Zoom", .key = Key::MouseWheel});
    game.InputActions().AddAction({"Zoom", input::ActionValueType::Axis1D});
    game.InputActions().AddContext(wheel_context);
    auto* log = dynamic_cast<ui::ScrollBox*>(viewport->Find("Log"));
    CHECK(log != nullptr && log->MaxOffset() > log->wheel_step);
    if (log == nullptr) return;
    game.SetUiPointerScale(0.75f, 0.75f);
    const WindowEvent wheel{.type = WindowEventType::Scroll, .dy = -1.0f};
    const WindowEvent over_log{.type = WindowEventType::MouseMove, .x = 900, .y = 300};
    const WindowEvent log_events[] = {over_log, wheel};
    ApplyWindowEvents(log_events, in);
    game.Tick(1.0f / 60.0f);
    CHECK(log->Offset() == log->wheel_step && game.InputActions().GetAxis1D("Zoom") == 0.0f);
    game.Tick(1.0f / 60.0f);
    CHECK(log->Offset() == log->wheel_step); // a wheel notch is applied only once

    const WindowEvent over_button{.type = WindowEventType::MouseMove, .x = 200, .y = 173};
    const WindowEvent button_events[] = {over_button, wheel};
    ApplyWindowEvents(button_events, in);
    game.Tick(1.0f / 60.0f);
    CHECK(log->Offset() == log->wheel_step && game.InputActions().GetAxis1D("Zoom") == -1.0f);

    // Mouse moves after a notch must not retroactively retarget it. Also
    // opposing notches at different targets must not cancel each other.
    const WindowEvent end_over_button[] = {over_log, wheel, over_button};
    ApplyWindowEvents(end_over_button, in);
    game.Tick(1.0f / 60.0f);
    CHECK(log->Offset() == log->wheel_step * 2.0f && game.InputActions().GetAxis1D("Zoom") == 0.0f);

    const WindowEvent wheel_up{.type = WindowEventType::Scroll, .dy = 1.0f};
    const WindowEvent split[] = {over_button, wheel, over_log, wheel_up};
    ApplyWindowEvents(split, in);
    game.Tick(1.0f / 60.0f);
    CHECK(log->Offset() == log->wheel_step && game.InputActions().GetAxis1D("Zoom") == -1.0f);

    auto* first_row = dynamic_cast<ui::Button*>(viewport->Find("LogRow0"));
    auto* next_row = dynamic_cast<ui::Button*>(viewport->Find("LogRow1"));
    CHECK(first_row != nullptr && next_row != nullptr);
    if (first_row == nullptr || next_row == nullptr) return;
    std::vector<int> selected;
    first_row->on_clicked = [&] { selected.push_back(0); };
    next_row->on_clicked = [&] { selected.push_back(1); };
    const auto reset_rows = [&] {
        log->ScrollTo(0);
        viewport->Layout(font);
        selected.clear();
    };
    // At this point a single notch puts row 1 exactly where row 0 was.
    // Delivering the same ordered input over two ticks is the control.
    reset_rows();
    ApplyWindowEvents(log_events, in);
    game.Tick(1.0f / 60.0f);
    const WindowEvent row_click[] = {press, release};
    ApplyWindowEvents(row_click, in);
    game.Tick(1.0f / 60.0f);
    CHECK(selected == std::vector<int>{1});

    reset_rows();
    const WindowEvent wheel_then_click[] = {over_log, wheel, press, release};
    ApplyWindowEvents(wheel_then_click, in);
    game.Tick(1.0f / 60.0f);
    CHECK(selected == std::vector<int>{1} && log->Offset() == log->wheel_step &&
          game.InputActions().GetAxis1D("Zoom") == 0.0f);

    reset_rows();
    const WindowEvent click_then_wheel[] = {over_log, press, release, wheel};
    ApplyWindowEvents(click_then_wheel, in);
    game.Tick(1.0f / 60.0f);
    CHECK(selected == std::vector<int>{0} && log->Offset() == log->wheel_step &&
          game.InputActions().GetAxis1D("Zoom") == 0.0f);

    // Committed characters must go to the field focused at their point in
    // the batch, not to the last field that happened to receive a click.
    game.SetUiPointerScale(1.0f, 1.0f);
    const WindowEvent field0{.type = WindowEventType::MouseMove, .x = 140, .y = 430};
    const WindowEvent field1{.type = WindowEventType::MouseMove, .x = 365, .y = 430};
    const auto typed = [](u32 cp) { return WindowEvent{.type = WindowEventType::Char, .codepoint = cp}; };
    const WindowEvent writes[] = {typed('Z'), field0, press, release, typed('A'), typed(0x1780),
        typed(0xD800), typed(0x110000), typed(0x08), field1, press, release, typed(0x1F600)};
    ApplyWindowEvents(writes, in);
    game.Tick(1.0f / 60.0f);
    auto* first_entry = dynamic_cast<ui::TextInput*>(viewport->Find("Entry0"));
    auto* second_entry = dynamic_cast<ui::TextInput*>(viewport->Find("Entry1"));
    CHECK(first_entry != nullptr && first_entry->text == "A\xE1\x9E\x80");
    CHECK(second_entry != nullptr && second_entry->text == "\xF0\x9F\x98\x80");
    game.Tick(1.0f / 60.0f);
    CHECK(first_entry != nullptr && first_entry->text == "A\xE1\x9E\x80");
    CHECK(second_entry != nullptr && second_entry->text == "\xF0\x9F\x98\x80");
    const WindowEvent refocus[] = {typed('X'), lost, gained, field0, press, release, typed('B')};
    ApplyWindowEvents(refocus, in);
    game.Tick(1.0f / 60.0f);
    CHECK(first_entry != nullptr && first_entry->text == "A\xE1\x9E\x80" "B");
    CHECK(second_entry != nullptr && second_entry->text == "\xF0\x9F\x98\x80");
    if (first_entry == nullptr || second_entry == nullptr) return;

    // Real editing key events, not the filtered WM_CHAR backspace byte.
    const WindowEvent back_down{.type = WindowEventType::Key, .key = Key::Backspace, .down = true};
    const WindowEvent back_up{.type = WindowEventType::Key, .key = Key::Backspace};
    const WindowEvent delete_down{.type = WindowEventType::Key, .key = Key::Delete, .down = true};
    const WindowEvent delete_up{.type = WindowEventType::Key, .key = Key::Delete};
    const auto send = [&](std::span<const WindowEvent> events, f32 dt = 1.0f / 60.0f) {
        ApplyWindowEvents(events, in);
        game.Tick(dt);
    };
    first_entry->SetText("");
    const WindowEvent undo_typo[] = {field0, press, release, typed('A'), typed(0x1780), back_down, back_up};
    send(undo_typo);
    CHECK(first_entry->text == "A");
    const WindowEvent before_text[] = {back_down, back_up, typed('B')};
    send(before_text);
    CHECK(first_entry->text == "B");

    first_entry->SetText("");
    const WindowEvent split_text[] = {typed('A'), typed(0x1780)};
    send(split_text);
    const WindowEvent native_repeat[] = {back_down, back_down};
    send(native_repeat); // a repeated native down and the held snapshot must not each delete
    CHECK(first_entry->text == "A");
    send(std::span{&back_up, 1});
    CHECK(first_entry->text == "A");

    // Delete goes to the field that owns focus at its original position.
    first_entry->SetText("");
    second_entry->SetText("\xF0\x9F\x98\x80" "Z");
    const WindowEvent field1_start{.type = WindowEventType::MouseMove, .x = 332, .y = 430};
    const WindowEvent transfer[] = {typed('X'), back_down, back_up, field1_start, press, release, delete_down, delete_up, typed('Y')};
    send(transfer);
    CHECK(first_entry->text.empty() && second_entry->text == "YZ");

    // Keep the held-key repeat cadence and snapshot-only input path.
    second_entry->SetText("ABCD");
    send(std::span{&back_down, 1});
    CHECK(second_entry->text == "ABC");
    game.Tick(0.2f);
    CHECK(second_entry->text == "ABC");
    for (int i = 0; i < 17; ++i) game.Tick(1.0f / 60.0f);
    CHECK(second_entry->text.size() < 3);
    send(std::span{&back_up, 1});
    second_entry->SetText("AB");
    in.SetButton(Key::Backspace, true);
    game.Tick(1.0f / 60.0f);
    CHECK(second_entry->text == "A");
    in.SetButton(Key::Backspace, false);
    game.Tick(1.0f / 60.0f);

    second_entry->SetText("AB");
    send(std::span{&back_down, 1});
    CHECK(second_entry->text == "A");
    const WindowEvent field1_end{.type = WindowEventType::MouseMove, .x = 500, .y = 430};
    const WindowEvent regain_with_edit[] = {lost, gained, field1_end, press, release, typed('X'), back_down, back_up};
    send(regain_with_edit);
    CHECK(second_entry->text == "A");

    input::InputMappingContext raw_backspace;
    raw_backspace.name = "RawBackspace";
    raw_backspace.bindings.push_back({.action = "RawBackspace", .key = Key::Backspace});
    game.InputActions().AddAction({"RawBackspace", input::ActionValueType::Bool});
    game.InputActions().AddContext(raw_backspace);
    const WindowEvent outside_editor[] = {move, press, release, back_down};
    send(outside_editor);
    CHECK(second_entry->text == "A" && game.InputActions().GetBool("RawBackspace"));
    send(std::span{&back_up, 1});

    using Commit = std::pair<int, std::string>;
    std::vector<Commit> commits;
    first_entry->on_committed = [&](const std::string& value) { commits.emplace_back(0, value); };
    second_entry->on_committed = [&](const std::string& value) { commits.emplace_back(1, value); };
    const WindowEvent enter_down{.type = WindowEventType::Key, .key = Key::Enter, .down = true};
    const WindowEvent enter_up{.type = WindowEventType::Key, .key = Key::Enter};
    const std::array gesture{field0, press, release, typed('A'), enter_down, enter_up, typed(0x1780)};
    const auto replay = [&](bool split) {
        commits.clear();
        first_entry->SetText("");
        if (split) {
            send(std::span(gesture).first(4));
            for (const auto& event : std::span(gesture).subspan(4)) send(std::span{&event, 1});
        } else {
            send(gesture);
        }
        return std::pair{commits, first_entry->text};
    };
    const auto split_result = replay(true);
    CHECK(split_result.first == std::vector<Commit>{{0, "A"}} && split_result.second == "A\xE1\x9E\x80");
    CHECK(replay(false) == split_result);

    // An Enter still held at frame end shouldn't resubmit, even when a
    // pointer click moves focus before the bridge reads its snapshot.
    commits.clear();
    first_entry->SetText("");
    second_entry->SetText("");
    const WindowEvent held_enter[] = {field0, press, release, typed('Q'), enter_down, enter_down,
                                     field1, press, release, typed('R')};
    send(held_enter);
    game.Tick(1.0f / 60.0f);
    CHECK(commits == std::vector<Commit>{{0, "Q"}} && second_entry->text == "R");
    send(std::span{&enter_up, 1});

    // Snapshot Enter and Gamepad A still accept, with no repeats.
    const auto hold_accept = [&](Key key) {
        in.SetButton(key, true);
        game.Tick(1.0f / 60.0f);
        game.Tick(1.0f / 60.0f);
        in.SetButton(key, false);
        game.Tick(1.0f / 60.0f);
    };
    hold_accept(Key::Enter);
    hold_accept(Key::GamepadA);
    CHECK(commits == std::vector<Commit>{{0, "Q"}, {1, "R"}, {1, "R"}});

    commits.clear();
    in.SetButton(Key::GamepadA, true);
    game.Tick(1.0f / 60.0f);
    const WindowEvent enter_tap[] = {enter_down, enter_up};
    send(enter_tap); // a held alternate accept still shares the accept latch
    CHECK(commits == std::vector<Commit>{{1, "R"}});
    in.SetButton(Key::GamepadA, false);
    game.Tick(1.0f / 60.0f);
    send(std::span{&enter_down, 1});
    const WindowEvent enter_after_regain[] = {lost, gained, enter_down, enter_up};
    send(enter_after_regain);
    CHECK(commits == std::vector<Commit>{{1, "R"}, {1, "R"}, {1, "R"}});

    const WindowEvent tab_down{.type = WindowEventType::Key, .key = Key::Tab, .down = true};
    const WindowEvent tab_up{.type = WindowEventType::Key, .key = Key::Tab};
    const WindowEvent shift_down{.type = WindowEventType::Key, .key = Key::RightShift, .down = true};
    const WindowEvent shift_up{.type = WindowEventType::Key, .key = Key::RightShift};
    const std::array forward{field0, press, release, tab_down, tab_up, typed(0x1780), enter_down, enter_up};
    const std::array backward{field1, press, release, shift_down, tab_down, shift_up, tab_up, typed('B'), enter_down, enter_up};
    const auto check_navigation = [&](auto events, bool split, int target, const std::string& content) {
        commits.clear();
        first_entry->SetText("");
        second_entry->SetText("");
        if (split) {
            for (const auto& event : events) send(std::span{&event, 1});
        } else {
            send(events);
        }
        CHECK(commits == std::vector<Commit>{{target, content}});
        CHECK(first_entry->text == (target == 0 ? content : ""));
        CHECK(second_entry->text == (target == 1 ? content : ""));
    };
    check_navigation(forward, true, 1, "\xE1\x9E\x80");
    check_navigation(forward, false, 1, "\xE1\x9E\x80");
    check_navigation(backward, true, 0, "B");
    check_navigation(backward, false, 0, "B");
    const std::array modifier_after_tab{field0, press, release, tab_down, shift_down, tab_up, shift_up,
                                       typed('C'), enter_down, enter_up};
    check_navigation(modifier_after_tab, false, 1, "C");
    first_entry->SetText("B");
    second_entry->SetText("");

    // A native held Tab takes one immediate step, then repeats with the
    // current modifier state only after the normal delay.
    commits.clear();
    const WindowEvent held_tab[] = {field0, press, release, tab_down, tab_down, typed('C'), enter_down, enter_up};
    send(held_tab);
    game.Tick(0.2f);
    send(enter_tap);
    CHECK(commits == std::vector<Commit>{{1, "C"}, {1, "C"}});
    const WindowEvent reverse_repeat[] = {shift_down};
    send(reverse_repeat);
    for (int i = 0; i < 14; ++i) game.Tick(1.0f / 60.0f);
    const WindowEvent stop_tab[] = {tab_up, shift_up, enter_down, enter_up};
    send(stop_tab);
    CHECK(commits == std::vector<Commit>{{1, "C"}, {1, "C"}, {0, "B"}});

    // Losing and immediately regaining window focus resets the held
    // Tab latch and drops the abandoned tap before replaying newer events.
    send(std::span{&tab_down, 1});
    commits.clear();
    first_entry->SetText("");
    second_entry->SetText("");
    const WindowEvent regain_tab[] = {tab_up, tab_down, tab_up, lost, gained,
                                     field0, press, release, tab_down, tab_up, typed('D'), enter_down, enter_up};
    send(regain_tab);
    CHECK(commits == std::vector<Commit>{{1, "D"}} && first_entry->text.empty());
    game.Tick(1.0f / 60.0f);
    CHECK(commits.size() == 1);

    // Row 2 is below the viewport when row 1 has focus. Verify both
    // navigation devices activate it and move it fully into view.
    game.SetUiPointerScale(0.75f, 0.75f);
    auto* third_row = dynamic_cast<ui::Button*>(viewport->Find("LogRow2"));
    CHECK(third_row != nullptr);
    if (third_row == nullptr) return;
    third_row->on_clicked = [&] { selected.push_back(2); };
    const WindowEvent row1_pos{.type = WindowEventType::MouseMove, .x = 900, .y = 380};
    const WindowEvent focus_second_row[] = {row1_pos, press, release};
    const auto tap_navigation = [&](Key key) {
        in.SetButton(key, true);
        game.Tick(1.0f / 60.0f);
        in.SetButton(key, false);
        game.Tick(1.0f / 60.0f);
    };
    for (auto [direction, accept] : {std::pair{Key::Down, Key::Enter}, std::pair{Key::GamepadDPadDown, Key::GamepadA}}) {
        reset_rows();
        ApplyWindowEvents(focus_second_row, in);
        game.Tick(1.0f / 60.0f);
        CHECK(selected == std::vector<int>{1} && third_row->Geometry().Intersect(log->Geometry()).Empty());
        tap_navigation(direction);
        tap_navigation(accept);
        CHECK(selected == std::vector<int>({1, 2}) && log->Offset() == 54.0f);
        CHECK(third_row->Geometry().Bottom() <= log->Geometry().Bottom());
    }

    game.EndPlay();
}

AETHER_TEST(Player_ScaledRenderSizeFollowsTheResolutionScale) {
    RenderSize full = ScaledRenderSize(1280, 720, 1.0f);
    CHECK(full.width == 1280 && full.height == 720);
    RenderSize three_quarters = ScaledRenderSize(1280, 720, 0.75f);
    CHECK(three_quarters.width == 960 && three_quarters.height == 540);
    RenderSize clamped_low = ScaledRenderSize(1280, 720, 0.01f); // held to a quarter
    CHECK(clamped_low.width == 320 && clamped_low.height == 180);
    RenderSize clamped_high = ScaledRenderSize(1280, 720, 2.0f);  // never larger than the window
    CHECK(clamped_high.width == 1280 && clamped_high.height == 720);
    RenderSize tiny = ScaledRenderSize(1, 1, 0.25f);
    CHECK(tiny.width == 1 && tiny.height == 1);
    RenderSize odd = ScaledRenderSize(1001, 563, 0.5f);
    CHECK(odd.width == 501 && odd.height == 282);
}

// The platform's lifecycle (§45.2): suspended, the game stands still and queued saves are written; resumed, it carries on without the time that
// passed; memory pressure is counted.
AETHER_TEST(Player_SuspendStopsTheGameWritesSavesAndResumeSkipsTheGap) {
    const stdfs::path dir = TestDir("Lifecycle");
    const stdfs::path pak = MakePak(dir, "Game.apak");
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    game.SetUserPaths(ResolveUserPaths("Demo", dir / "user"));
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    for (int i = 0; i < 30; ++i) game.Tick(1.0f / 60.0f);
    const GameStats before = game.Stats();
    CHECK(before.frames == 30);

    // A save is queued, then the app goes to the background: it is on disk before Dispatch returns.
    save::GameSettings settings;
    settings.language = "fr";
    game.Saves()->SaveAsync("pause", settings);
    platform::MockLifecycleBackend backend(game.Platform());
    backend.InjectSuspend();
    CHECK(game.Suspended());
    CHECK(stdfs::exists(game.Saves()->Directory() / "pause.asav"));
    // Suspended, time does not pass however long the host says it did.
    for (int i = 0; i < 10; ++i) game.Tick(1.0f);
    CHECK(game.Stats().frames == before.frames && std::fabs(game.Stats().time - before.time) < 1e-6);

    // Resumed: the first frame ignores the time that was spent away; then time runs again.
    backend.InjectResume();
    CHECK(!game.Suspended());
    game.Tick(5.0f);
    CHECK(std::fabs(game.Stats().time - before.time) < 1e-6);
    game.Tick(1.0f / 60.0f);
    CHECK(game.Stats().time > before.time && game.Stats().time < before.time + 0.1);

    backend.InjectMemoryPressure(platform::MemoryLevel::Critical);
    backend.InjectMemoryPressure(platform::MemoryLevel::Moderate);
    CHECK(game.MemoryPressureEvents() == 2 && game.CriticalMemoryPressureEvents() == 1);
    game.EndPlay();
}

// A package whose source images were stripped: the renderer's texture loader decodes the cooked copy instead.
AETHER_TEST(Player_LoadsATextureFromItsCookedCopyWhenTheSourceIsStripped) {
    const stdfs::path dir = TestDir("StrippedTexture");
    // A 40 x 24 colour gradient, cooked as ASTC 6x6.
    const u32 w = 40, h = 24;
    std::vector<u8> source(static_cast<usize>(w) * h * 4);
    for (u32 y = 0; y < h; ++y) {
        for (u32 x = 0; x < w; ++x) {
            u8* p = &source[(static_cast<usize>(y) * w + x) * 4];
            p[0] = static_cast<u8>(x * 255 / (w - 1)), p[1] = static_cast<u8>(y * 255 / (h - 1)), p[2] = 128, p[3] = 255;
        }
    }
    cook::TextureCookSettings settings;
    settings.target = cook::TextureTarget::Mobile;
    settings.quality = 3;
    const cook::CookedTexture cooked = cook::CookTexture(source, w, h, settings);
    CHECK(cooked.format == cook::TextureFormat::ASTC_6x6);
    json manifest = Manifest("Scenes/start.ascene", "unused");
    manifest["assets"] = json::array({{{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Textures/grad.png"}, {"importer", "Texture"},
                                       {"cooked", "Cooked/grad.atex"}, {"cooked_format", "astc6x6"}}});
    pak::PakWriter writer;
    CHECK(writer.Add("Manifest.json", manifest.dump()));
    CHECK(writer.Add("Content/Scenes/start.ascene", json{{"$type", "Scene"}, {"$version", 1}, {"entities", json::array()}}.dump()));
    CHECK(writer.Add("Cooked/grad.atex", cook::SaveAtex(cooked))); // no Content/Textures/grad.png
    const stdfs::path pak = dir / "Game.apak";
    CHECK(writer.Write(pak.string()));
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));

    assets::ImageData image;
    CHECK(LoadPackageTexture(package, "Textures/grad.png", image, &error));
    CHECK(image.width == w && image.height == h && image.pixels.size() == source.size());
    f64 worst = 0;
    for (usize i = 0; i < source.size(); ++i) worst = std::max(worst, std::fabs(static_cast<f64>(source[i]) - image.pixels[i]));
    CHECK(worst < 24.0); // lossy, but the same picture
    // Neither the source nor a cooked copy: refused with a reason.
    CHECK(!LoadPackageTexture(package, "Textures/none.png", image, &error) && error.find("none.png") != std::string::npos);
}

AETHER_TEST(Player_FixedRateAndPatchPaks) {
    const stdfs::path dir = TestDir("Patch");
    // The base runs at 30 Hz; a later pak replaces the manifest and scene.
    const stdfs::path base = MakePak(dir, "0_Base.apak", 30.0f, "Player");
    GamePackage package;
    CHECK(package.Mount(base.string(), 0));
    Game game(package);
    CHECK(game.LoadStartupScene());
    game.BeginPlay();
    for (int i = 0; i < 60; ++i) game.Tick(1.0f / 60.0f);
    CHECK(game.Stats().fixed_steps == 30);

    const stdfs::path patch = MakePak(dir, "1_Patch.apak", 60.0f, "Hero");
    const std::vector<std::string> paks = GamePackage::FindPaks(dir);
    CHECK(paks.size() == 2 && paks[1] == patch.string());
    GamePackage patched;
    for (usize i = 0; i < paks.size(); ++i) CHECK(patched.Mount(paks[i], static_cast<int>(i)));
    Game game2(patched);
    CHECK(game2.LoadStartupScene());
    CHECK(!FindTagged(game2.GetWorld(), "Hero").IsNull() && FindTagged(game2.GetWorld(), "Player").IsNull());
}

AETHER_TEST(Player_Refusals) {
    std::string error;
    GamePackage empty;
    CHECK(!empty.LoadManifest(&error) && error.find("Nothing is mounted") != std::string::npos);
    Game no_manifest(empty);
    CHECK(!no_manifest.LoadStartupScene(&error));

    const stdfs::path dir = TestDir("Refuse");
    pak::PakWriter writer;
    writer.Add("Content/readme.txt", std::string("hi"));
    CHECK(writer.Write((dir / "NoManifest.apak").string()));
    GamePackage package;
    CHECK(package.Mount((dir / "NoManifest.apak").string()));
    CHECK(!package.LoadManifest(&error) && error.find("No Manifest.json") != std::string::npos);
    CHECK(!package.Mount((dir / "missing.apak").string(), 0, &error));

    GamePackage good;
    CHECK(good.Mount(MakePak(dir, "Game.apak").string()));
    Game game(good);
    CHECK(!game.LoadScene("Scenes/missing.ascene", &error) && error.find("Scenes/missing.ascene") != std::string::npos);
    CHECK(game.LoadStartupScene(&error));
}

AETHER_TEST(Player_PlaysWhatTheCookerCooked) {
    // A project cooked by aether_cook's library, then played from its pak.
    const stdfs::path dir = TestDir("Cooked");
    ProjectPaths paths;
    std::string error;
    CHECK(CreateProject(dir, "Cooked", &paths, &error));
    const json scene = {{"$type", "Scene"},
                        {"$version", 1},
                        {"entities", json::array({{{"components", {{"Transform", Transform3(4, 5, 6)},
                                                                   {"Tags", TagsJson("Spawn")}}}}})}};
    stdfs::create_directories(paths.content / "Scenes");
    std::ofstream(paths.content / "Scenes/main.ascene", std::ios::binary) << scene.dump(2);
    ProjectSettings settings;
    CHECK(LoadProject(paths.file, settings, &error));
    settings.startup_scene = "Scenes/main.ascene";
    settings.fixed_timestep_hz = 50.0f;
    CHECK(SaveProject(paths.file, settings, &error));

    cook::CookOptions options;
    options.project_file = paths.file;
    options.output_dir = dir / "Build";
    options.configuration = cook::BuildConfiguration::Shipping;
    const cook::CookReport report = cook::Cook(options);
    CHECK(report.ok);

    GamePackage package;
    for (const std::string& pak : GamePackage::FindPaks(dir / "Build")) CHECK(package.Mount(pak));
    CHECK(package.LoadManifest(&error));
    CHECK(package.Manifest().configuration == cook::BuildConfiguration::Shipping && package.Manifest().project == "Cooked");
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    const Entity spawn = FindTagged(game.GetWorld(), "Spawn");
    CHECK(!spawn.IsNull() && game.GetWorld().GetComponent<Transform>(spawn)->position.y == 5.0f);
    game.BeginPlay();
    for (int i = 0; i < 10; ++i) game.Tick(0.1f);
    CHECK(game.Stats().fixed_steps == 50); // 1 s at 50 Hz
}

// ---------------------------------------------------------------------------
// Level sequences in the player (Phase 27 step 4, §27.4)
// ---------------------------------------------------------------------------

namespace {

seq::LevelSequence ShowSequence(const EntityGuid& actor, const std::string& prefab_path) {
    seq::LevelSequence s;
    s.duration = 2.0f;
    seq::Track move;
    move.id = "move";
    move.type = seq::TrackType::Transform;
    move.binding = actor;
    move.channels = {seq::Channel{"x", {seq::Key{0, 0, seq::Interp::Linear, 0, 0}, seq::Key{1, 10, seq::Interp::Linear, 0, 0}}},
                     seq::Channel{"y", {}}, seq::Channel{"z", {}}};
    seq::Track spawn;
    spawn.id = "crate";
    spawn.type = seq::TrackType::Spawn;
    seq::SpawnKey key;
    key.time = 0.5f;
    key.duration = 0.0f;
    key.prefab = prefab_path;
    key.position = Vec3(7, 8, 9);
    spawn.spawns = {key};
    s.tracks = {move, spawn};
    return s;
}

} // namespace

AETHER_TEST(Player_PlaysASequenceFromAPak) {
    const stdfs::path dir = TestDir("Sequence");
    const std::string prefab = assets::ToString(assets::NewAssetGuid());
    const EntityGuid actor{0xA11CE, 0xB0B};
    const json crate = {{"$type", "Prefab"},
                        {"$version", 1},
                        {"entities", json::array({{{"id", 1}, {"parent", 0}, {"components", {{"Transform", Transform3(0, 0, 0)}, {"Tags", TagsJson("Crate")}}}}})}};
    SequenceComponent player_sequence;
    player_sequence.sequence = "Sequences/Show.asequence";
    player_sequence.auto_play = true;
    const json scene = {{"$type", "Scene"},
                        {"$version", 1},
                        {"entities", json::array({{{"guid", ToString(actor)}, {"components", {{"Transform", Transform3(0, 0, 0)}, {"Tags", TagsJson("Actor")}}}},
                                                  {{"components", {{"SequenceComponent", reflect::ToJson(player_sequence)}}}}})}};
    json manifest = Manifest("Scenes/start.ascene", prefab);
    manifest["assets"] = json::array({{{"guid", prefab}, {"path", "Prefabs/crate.aprefab"}, {"importer", "Prefab"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Scenes/start.ascene"}, {"importer", "Scene"}},
                                      {{"guid", assets::ToString(assets::NewAssetGuid())}, {"path", "Sequences/Show.asequence"}, {"importer", "Sequence"}}});
    pak::PakWriter writer;
    writer.Add("Manifest.json", manifest.dump(2));
    writer.Add("Content/Scenes/start.ascene", scene.dump(2));
    writer.Add("Content/Prefabs/crate.aprefab", crate.dump(2));
    writer.Add("Content/Sequences/Show.asequence", seq::SequenceToJson(ShowSequence(actor, "Prefabs/crate.aprefab")).dump(2));
    const stdfs::path file = dir / "Game.apak";
    std::string error;
    CHECK(writer.Write(file.string(), &error));

    GamePackage package;
    CHECK(package.Mount(file.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    const Entity mover = FindTagged(game.GetWorld(), "Actor");
    CHECK(!mover.IsNull());
    CHECK(FindTagged(game.GetWorld(), "Crate").IsNull()); // the prefab appears at t = 0.5
    for (int i = 0; i < 4; ++i) game.Tick(0.25f); // t = 1.0
    CHECK(std::fabs(game.GetWorld().GetComponent<Transform>(mover)->position.x - 10.0f) < 0.01f);
    const Entity crate_entity = FindTagged(game.GetWorld(), "Crate");
    CHECK(!crate_entity.IsNull());
    if (!crate_entity.IsNull()) {
        const Transform* t = game.GetWorld().GetComponent<Transform>(crate_entity);
        CHECK(t->position.x == 7.0f && t->position.y == 8.0f && t->position.z == 9.0f);
    }
    for (int i = 0; i < 4; ++i) game.Tick(0.25f); // past the end: it stays at the last key
    CHECK(std::fabs(game.GetWorld().GetComponent<Transform>(mover)->position.x - 10.0f) < 0.01f);
    CHECK(game.Warnings().empty());
}

AETHER_TEST(Player_WarnsAboutAMissingSequence) {
    const stdfs::path dir = TestDir("MissingSequence");
    const std::string prefab = assets::ToString(assets::NewAssetGuid());
    SequenceComponent c;
    c.sequence = "Sequences/Nope.asequence";
    c.auto_play = true;
    const json scene = {{"$type", "Scene"},
                        {"$version", 1},
                        {"entities", json::array({{{"components", {{"SequenceComponent", reflect::ToJson(c)}}}}})}};
    pak::PakWriter writer;
    writer.Add("Manifest.json", Manifest("Scenes/start.ascene", prefab).dump(2));
    writer.Add("Content/Scenes/start.ascene", scene.dump(2));
    const stdfs::path file = dir / "Game.apak";
    std::string error;
    CHECK(writer.Write(file.string(), &error));
    GamePackage package;
    CHECK(package.Mount(file.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    for (int i = 0; i < 3; ++i) game.Tick(0.1f);
    CHECK(game.Warnings().size() == 1 && game.Warnings()[0].find("Nope.asequence") != std::string::npos); // once, not each frame
}

AETHER_TEST(Player_CooksSequencesAsAnAssetType) {
    const stdfs::path dir = TestDir("CookedSequence");
    ProjectPaths paths;
    std::string error;
    CHECK(CreateProject(dir, "Cinematic", &paths, &error));
    const EntityGuid actor{0xCAFE, 0xF00D};
    SequenceComponent c;
    c.sequence = "Sequences/Move.asequence";
    c.auto_play = true;
    const json scene = {{"$type", "Scene"},
                        {"$version", 1},
                        {"entities", json::array({{{"guid", ToString(actor)}, {"components", {{"Transform", Transform3(0, 0, 0)}, {"Tags", TagsJson("Actor")}}}},
                                                  {{"components", {{"SequenceComponent", reflect::ToJson(c)}}}}})}};
    stdfs::create_directories(paths.content / "Scenes");
    stdfs::create_directories(paths.content / "Sequences");
    std::ofstream(paths.content / "Scenes/main.ascene", std::ios::binary) << scene.dump(2);
    seq::LevelSequence s = ShowSequence(actor, "none");
    s.tracks.pop_back(); // just the move
    std::ofstream(paths.content / "Sequences/Move.asequence", std::ios::binary) << seq::SequenceToJson(s).dump(2);
    ProjectSettings settings;
    CHECK(LoadProject(paths.file, settings, &error));
    settings.startup_scene = "Scenes/main.ascene";
    settings.always_cook = {"Sequences/"}; // a scene names its sequences by path, which the cooker doesn't follow yet
    CHECK(SaveProject(paths.file, settings, &error));
    cook::CookOptions options;
    options.project_file = paths.file;
    options.output_dir = dir / "Build";
    options.configuration = cook::BuildConfiguration::Shipping;
    CHECK(cook::Cook(options).ok);

    GamePackage package;
    for (const std::string& pak : GamePackage::FindPaks(dir / "Build")) CHECK(package.Mount(pak));
    CHECK(package.LoadManifest(&error));
    const GameManifest::Asset* asset = package.FindAsset("Sequences/Move.asequence");
    CHECK(asset != nullptr && asset->importer == "Sequence");
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    for (int i = 0; i < 10; ++i) game.Tick(0.1f);
    const Entity mover = FindTagged(game.GetWorld(), "Actor");
    CHECK(!mover.IsNull() && std::fabs(game.GetWorld().GetComponent<Transform>(mover)->position.x - 10.0f) < 0.01f);
    CHECK(game.Warnings().empty());
}

#if AETHER_TEST_PLAYER_PHYSICS
AETHER_TEST(Player_SimulatesPhysics) {
    if (!Game::HasPhysics()) return; // a build without the physics module
    const stdfs::path dir = TestDir("Physics");
    // A ball 10 m up and a floor under it.
    RigidBody dynamic;
    RigidBody fixed;
    fixed.motion = BodyMotion::Static;
    SphereCollider sphere;
    sphere.radius = 0.5f;
    BoxCollider box;
    box.half_extents = Vec3(20, 0.5f, 20);
    const json ball = {{"Transform", Transform3(0, 10, 0)},
                       {"Tags", TagsJson("Ball")},
                       {"RigidBody", reflect::ToJson(dynamic)},
                       {"SphereCollider", reflect::ToJson(sphere)}};
    const json floor = {{"Transform", Transform3(0, -0.5f, 0)},
                        {"RigidBody", reflect::ToJson(fixed)},
                        {"BoxCollider", reflect::ToJson(box)}};
    const json scene = {{"$type", "Scene"},
                        {"$version", 1},
                        {"entities", json::array({{{"components", ball}}, {{"components", floor}}})}};
    pak::PakWriter writer;
    writer.Add("Manifest.json", Manifest("Scenes/start.ascene", assets::ToString(assets::NewAssetGuid())).dump());
    writer.Add("Content/Scenes/start.ascene", scene.dump());
    CHECK(writer.Write((dir / "Game.apak").string()));
    GamePackage package;
    CHECK(package.Mount((dir / "Game.apak").string()));
    Game game(package);
    CHECK(game.LoadStartupScene());
    game.BeginPlay();
    CHECK(game.Stats().physics_bodies == 2);
    const Entity e = FindTagged(game.GetWorld(), "Ball");
    // The opt-in multiplayer client must not advance Jolt between snapshots.
    game.SetAuthoritativePhysicsClient(true);
    std::string reload_error;
    CHECK(!game.LoadStartupScene(&reload_error)); // external UDP World must not dangle
    CHECK(reload_error.find("authoritative multiplayer") != std::string::npos);
    for (int i = 0; i < 30; ++i) game.Tick(1.0f / 60.0f);
    CHECK(std::fabs(game.GetWorld().GetComponent<Transform>(e)->position.y - 10.0f) < 0.001f);
    // Default single-player physics still steps when opt-in is disabled.
    game.SetAuthoritativePhysicsClient(false);
    for (int i = 0; i < 30; ++i) game.Tick(1.0f / 60.0f);
    const f32 half_second = game.GetWorld().GetComponent<Transform>(e)->position.y;
    CHECK(half_second < 9.0f && half_second > 8.0f); // ~10 - g t^2 / 2 = 8.77
    for (int i = 0; i < 240; ++i) game.Tick(1.0f / 60.0f);
    const f32 rest = game.GetWorld().GetComponent<Transform>(e)->position.y;
    CHECK(rest > 0.3f && rest < 0.7f); // on the floor
}

AETHER_TEST(Player_RealUdpSnapshotsShareGameWorld) {
    if (!Game::HasPhysics()) return;
    // Exercise the shipped host's real UDP path against a cooked Game World
    // and its live PhysicsScene, not the headless client's private World.
    const stdfs::path dir = TestDir("UdpGameWorld");
    GamePackage package;
    CHECK(package.Mount(MakePak(dir, "Game.apak").string()));
    Game game(package);
    CHECK(game.LoadStartupScene());
    PhysicsScene* physics = game.PhysicsQueries();
    CHECK(physics != nullptr);
    if (!physics) return;
    game.BeginPlay();

    server::RegisterServerComponents();
    World server_world;
    net::NetPhysicsState motion;
    motion.linear_velocity = Vec3(1, 2, 3);
    motion.angular_velocity = Vec3(0, 1, 0);
    const Entity source = server_world.CreateEntity(
        Transform{Vec3(10, 4, 0), Quaternion::Identity()}, motion);
    server::ServerConfig server_config;
    server_config.port = 0;
    server_config.lan_advertise = false;
    server_config.build_id = 123;
    server::DedicatedServer server;
    std::string error;
    if (!server.Start(server_config, server_world, &error)) {
        std::printf("    (no UDP here: %s)\n", error.c_str());
        game.EndPlay();
        return;
    }

    // A real UDP relay allows deterministic downstream datagram loss without
    // adding fault-injection hooks to the shipped Net/Physics modules.
    net::UdpSocket relay;
    CHECK(relay.Open(0, &error));
    if (!relay.IsOpen()) {
        game.EndPlay();
        server.Stop();
        return;
    }
    const net::Address server_endpoint = net::Address::Loopback(server.Port());
    net::Address client_endpoint;
    bool drop_downstream = false;
    u32 dropped_downstream = 0;
    const auto pump_udp = [&] {
        net::Address from;
        std::vector<u8> packet;
        while (relay.Receive(from, packet)) {
            if (from == server_endpoint) {
                if (drop_downstream) {
                    ++dropped_downstream;
                } else if (client_endpoint.port != 0) {
                    CHECK(relay.Send(client_endpoint, std::span<const u8>(packet.data(), packet.size())));
                }
            } else {
                client_endpoint = from;
                CHECK(relay.Send(server_endpoint, std::span<const u8>(packet.data(), packet.size())));
            }
        }
    };

    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto now = [&] { return std::chrono::duration<f64>(Clock::now() - start).count(); };
    server::NetClient client;
    CHECK(client.UseWorld(game.GetWorld()));
    CHECK(&client.GetWorld() == &game.GetWorld());
    u32 accepted = 0, jolt_verified = 0;
    bool saw_initial = false, saw_updated = false;
    const Quaternion updated_rotation = Quaternion::FromAxisAngle(Vec3(0, 1, 0), Radians(90.0f));
    client.OnSnapshotApplied([&](World& world) {
        CHECK(&world == &game.GetWorld());
        // Exactly the bridge used by aether_player after an accepted snapshot.
        ApplyAuthoritativePhysicsSnapshot<net::NetPhysicsState>(world, *physics);
        ++accepted;
        // Real UDP snapshots must reconcile the shipped Game's live Jolt body,
        // including its tracked pose and activation, before render sampling.
        world.ForEach<Transform, RigidBody, net::NetPhysicsState>(
            [&](Transform& transform, RigidBody& body, net::NetPhysicsState& motion_state) {
                CHECK(!body.body_id.IsInvalid());
                if (body.body_id.IsInvalid()) return;
                const Vec3 position = physics->Physics().GetPosition(body.body_id);
                const Quaternion rotation = physics->Physics().GetRotation(body.body_id);
                const f32 dot = rotation.x * transform.rotation.x + rotation.y * transform.rotation.y +
                                rotation.z * transform.rotation.z + rotation.w * transform.rotation.w;
                CHECK((position - transform.position).Length() < 0.011f);
                CHECK(std::fabs(dot) > 0.999f);
                CHECK(physics->Physics().BodyInterface().IsActive(body.body_id) != motion_state.sleeping);
                ++jolt_verified;
            });
        CHECK(ReconcileAuthoritativePhysicsPose<net::NetPhysicsState>(world, *physics) == 0);
        world.ForEach<Transform, net::NetPhysicsState>(
            [&](Transform& transform, net::NetPhysicsState& state) {
                if (std::fabs(transform.position.x - 10.0f) < 0.01f &&
                    std::fabs(state.linear_velocity.x - 1.0f) < 0.01f)
                    saw_initial = true;
                if (std::fabs(transform.position.x - 25.0f) < 0.01f &&
                    std::fabs(transform.rotation.y - updated_rotation.y) < 0.01f &&
                    std::fabs(transform.rotation.w - updated_rotation.w) < 0.01f &&
                    std::fabs(state.linear_velocity.x - 7.0f) < 0.01f &&
                    std::fabs(state.angular_velocity.z - 3.0f) < 0.01f && state.sleeping)
                    saw_updated = true;
            });
    });
    server::NetClientConfig client_config;
    client_config.server = net::Address::Loopback(relay.LocalAddress().port);
    client_config.build_id = 123;
    client_config.send_rpc = false; // shipped player does not send the smoke-test Ping
    client_config.duration = 1.5;
    client_config.join_timeout = 3.0;
    CHECK(client.Start(client_config, now(), &error));
    CHECK(client.Replication() != nullptr);
    // The shipped host uses a cooked World/PhysicsScene; network spawns get
    // their local collider here, while the server owns all replicated motion.
    client.Replication()->OnSpawn(server::kSceneArchetype, [](World& world, Entity entity, const net::NetIdentity&) {
        RigidBody body;
        body.motion = BodyMotion::Dynamic;
        world.AddComponent(entity, body);
        SphereCollider sphere;
        sphere.radius = 0.5f;
        world.AddComponent(entity, sphere);
    });
    net::SnapshotInterpolation visual(game.GetWorld(), *client.Replication());
    visual.SetRenderOnly(true);
    CHECK(!client.UseWorld(game.GetWorld())); // World cannot change after Start
    game.SetAuthoritativePhysicsClient(true);
    bool moved = false;
    bool sampled_visual = false;
    bool gap_started = false, gap_finished = false, resumed_after_gap = false;
    bool loss_started = false, loss_finished = false, resumed_after_loss = false;
    f64 gap_until = 0.0, loss_until = 0.0;
    u32 accepted_at_gap_end = 0, accepted_at_loss_end = 0;
    u32 poll_iteration = 0;
    while (!client.Done() && now() < 6.0) {
        const f64 tick_now = now();
        // A deterministic 180 ms snapshot-transmission gap exercises recovery
        // from missing updates without pretending to inject UDP packet loss.
        if (saw_updated && !gap_started) {
            gap_started = true;
            gap_until = tick_now + 0.18;
        }
        if (resumed_after_gap && !loss_started) {
            loss_started = true;
            loss_until = tick_now + 0.18;
        }
        drop_downstream = loss_started && tick_now < loss_until;
        if (loss_started && !loss_finished && !drop_downstream) {
            loss_finished = true;
            accepted_at_loss_end = accepted;
        }
        // Forward actual OS UDP datagrams through the relay; during the loss
        // window only server->client datagrams are discarded. The server
        // continues ticking and transmitting, unlike the snapshot-gap phase.
        pump_udp();
        if (!gap_started || tick_now >= gap_until) {
            if (gap_started && !gap_finished) {
                gap_finished = true;
                accepted_at_gap_end = accepted;
            }
            server.Tick(tick_now);
        }
        pump_udp();
        client.Tick(tick_now);
        pump_udp();
        if (gap_finished && accepted > accepted_at_gap_end) resumed_after_gap = true;
        if (loss_finished && accepted > accepted_at_loss_end) resumed_after_loss = true;
        if (saw_initial && !moved) {
            server_world.GetComponent<Transform>(source)->position = Vec3(25, 4, 0);
            server_world.GetComponent<Transform>(source)->rotation = updated_rotation;
            auto* state = server_world.GetComponent<net::NetPhysicsState>(source);
            state->linear_velocity = Vec3(7, 0, 0);
            state->angular_velocity = Vec3(0, 0, 3);
            state->sleeping = true;
            moved = true;
        }
        game.Tick(1.0f / 60.0f); // authoritative mode: never step local Jolt
        visual.Update(now()); // shipped player's render-only interpolation path
        game.GetWorld().ForEach<net::NetIdentity, net::NetPhysicsState>(
            [&](const net::NetIdentity& identity, const net::NetPhysicsState& motion_state) {
                Transform sampled;
                if (!visual.SampleRenderTransform(identity.net_id, sampled)) return;
                sampled_visual = true;
                Transform authoritative;
                if (!client.Replication()->ReadReplicated(identity.net_id, GetComponentId<Transform>(), &authoritative))
                    return;
                const Entity entity = client.Replication()->FindEntity(identity.net_id);
                const Transform* current = game.GetWorld().IsAlive(entity)
                                               ? game.GetWorld().GetComponent<Transform>(entity) : nullptr;
                CHECK(current != nullptr);
                if (current) {
                    // Render sampling must not rewind any accepted authoritative ECS pose.
                    CHECK(std::fabs(current->position.x - authoritative.position.x) < 0.01f);
                    CHECK(std::fabs(current->rotation.y - authoritative.rotation.y) < 0.01f);
                    CHECK(std::fabs(current->rotation.w - authoritative.rotation.w) < 0.01f);
                }
                net::NetPhysicsState authoritative_motion;
                if (client.Replication()->ReadReplicated(identity.net_id, GetComponentId<net::NetPhysicsState>(),
                                                         &authoritative_motion)) {
                    CHECK(std::fabs(motion_state.linear_velocity.x - authoritative_motion.linear_velocity.x) < 0.01f);
                    CHECK(std::fabs(motion_state.angular_velocity.z - authoritative_motion.angular_velocity.z) < 0.01f);
                    CHECK(motion_state.sleeping == authoritative_motion.sleeping);
                }
            });
        // Deliberately vary UDP polling cadence to exercise bursty snapshot arrival.
        // This is jitter coverage, not a packet-loss simulation.
        std::this_thread::sleep_for(std::chrono::milliseconds((++poll_iteration % 11 == 0) ? 18 : 2));
    }
    CHECK(client.Done() && client.Result().joined);
    CHECK(client.Result().snapshots > 0 && accepted > 0);
    CHECK(saw_initial && saw_updated);
    CHECK(jolt_verified > 0);
    CHECK(gap_started && gap_finished && resumed_after_gap);
    CHECK(loss_started && loss_finished && dropped_downstream > 0 && resumed_after_loss);
    CHECK(sampled_visual);
    CHECK(client.Result().rpcs_sent == 0);
    game.SetAuthoritativePhysicsClient(false);
    game.EndPlay();
    server.Stop();
}


AETHER_TEST(Player_RealUdpRejoinReconcilesFreshJoltWorld) {
    if (!Game::HasPhysics()) return;
    // A disconnected player reconnects with a new UDP session and a fresh
    // cooked Game/PhysicsScene. No production NetClient restart API is assumed.
    const stdfs::path dir = TestDir("UdpRejoinGameWorld");
    GamePackage package;
    CHECK(package.Mount(MakePak(dir, "Game.apak").string()));
    server::RegisterServerComponents();
    World server_world;
    net::NetPhysicsState motion;
    motion.linear_velocity = Vec3(1, 2, 3);
    const Entity source = server_world.CreateEntity(
        Transform{Vec3(10, 4, 0), Quaternion::Identity()}, motion);
    server::ServerConfig server_config;
    server_config.port = 0;
    server_config.lan_advertise = false;
    server_config.build_id = 123;
    server::DedicatedServer server;
    std::string error;
    if (!server.Start(server_config, server_world, &error)) {
        std::printf("    (no UDP here: %s)\n", error.c_str());
        return;
    }
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto now = [&] { return std::chrono::duration<f64>(Clock::now() - start).count(); };
    const Quaternion rejoined_rotation = Quaternion::FromAxisAngle(Vec3(0, 1, 0), Radians(90.0f));
    u32 total_accepted = 0, total_jolt_verified = 0;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (attempt == 1) {
            // The authoritative server survives the disconnect; the next
            // connection must receive its latest pose and motion, not old state.
            auto* transform = server_world.GetComponent<Transform>(source);
            transform->position = Vec3(25, 4, 0);
            transform->rotation = rejoined_rotation;
            auto* state = server_world.GetComponent<net::NetPhysicsState>(source);
            state->linear_velocity = Vec3(7, 0, 0);
            state->angular_velocity = Vec3(0, 0, 3);
            state->sleeping = true;
        }
        Game game(package);
        CHECK(game.LoadStartupScene());
        PhysicsScene* physics = game.PhysicsQueries();
        CHECK(physics != nullptr);
        if (!physics) break;
        game.BeginPlay();
        server::NetClient client;
        CHECK(client.UseWorld(game.GetWorld()));
        u32 accepted = 0, jolt_verified = 0;
        bool saw_authoritative = false, sampled_visual = false;
        client.OnSnapshotApplied([&](World& world) {
            CHECK(&world == &game.GetWorld());
            ApplyAuthoritativePhysicsSnapshot<net::NetPhysicsState>(world, *physics);
            ++accepted;
            world.ForEach<Transform, RigidBody, net::NetPhysicsState>(
                [&](Transform& transform, RigidBody& body, net::NetPhysicsState& state) {
                    CHECK(!body.body_id.IsInvalid());
                    if (body.body_id.IsInvalid()) return;
                    const Vec3 position = physics->Physics().GetPosition(body.body_id);
                    const Quaternion rotation = physics->Physics().GetRotation(body.body_id);
                    const f32 dot = rotation.x * transform.rotation.x + rotation.y * transform.rotation.y +
                                    rotation.z * transform.rotation.z + rotation.w * transform.rotation.w;
                    CHECK((position - transform.position).Length() < 0.011f);
                    CHECK(std::fabs(dot) > 0.999f);
                    CHECK(physics->Physics().BodyInterface().IsActive(body.body_id) != state.sleeping);
                    if (std::fabs(transform.position.x - (attempt ? 25.0f : 10.0f)) < 0.01f &&
                        std::fabs(state.linear_velocity.x - (attempt ? 7.0f : 1.0f)) < 0.01f &&
                        std::fabs(state.angular_velocity.z - (attempt ? 3.0f : 0.0f)) < 0.01f &&
                        state.sleeping == (attempt == 1)) saw_authoritative = true;
                    ++jolt_verified;
                });
            CHECK(ReconcileAuthoritativePhysicsPose<net::NetPhysicsState>(world, *physics) == 0);
        });
        server::NetClientConfig client_config;
        client_config.server = net::Address::Loopback(server.Port());
        client_config.build_id = 123;
        client_config.send_rpc = false;
        client_config.duration = 0.45;
        client_config.join_timeout = 3.0;
        CHECK(client.Start(client_config, now(), &error));
        CHECK(client.Replication() != nullptr);
        if (!client.Replication()) {
            game.EndPlay();
            break;
        }
        client.Replication()->OnSpawn(server::kSceneArchetype,
            [](World& world, Entity entity, const net::NetIdentity&) {
                RigidBody body;
                body.motion = BodyMotion::Dynamic;
                world.AddComponent(entity, body);
                SphereCollider sphere;
                sphere.radius = 0.5f;
                world.AddComponent(entity, sphere);
            });
        net::SnapshotInterpolation visual(game.GetWorld(), *client.Replication());
        visual.SetRenderOnly(true);
        game.SetAuthoritativePhysicsClient(true);
        const f64 deadline = now() + 4.0;
        while (!client.Done() && now() < deadline) {
            server.Tick(now());
            client.Tick(now());
            game.Tick(1.0f / 60.0f); // client Jolt must not simulate authoritative motion
            visual.Update(now());
            game.GetWorld().ForEach<net::NetIdentity, net::NetPhysicsState>(
                [&](const net::NetIdentity& identity, const net::NetPhysicsState& state) {
                    Transform sampled;
                    if (!visual.SampleRenderTransform(identity.net_id, sampled)) return;
                    sampled_visual = true;
                    Transform authoritative;
                    if (!client.Replication()->ReadReplicated(identity.net_id, GetComponentId<Transform>(),
                                                              &authoritative)) return;
                    const Entity entity = client.Replication()->FindEntity(identity.net_id);
                    const Transform* current = game.GetWorld().IsAlive(entity)
                        ? game.GetWorld().GetComponent<Transform>(entity) : nullptr;
                    CHECK(current != nullptr);
                    if (!current) return;
                    CHECK((current->position - authoritative.position).Length() < 0.011f);
                    net::NetPhysicsState replicated_motion;
                    if (client.Replication()->ReadReplicated(identity.net_id, GetComponentId<net::NetPhysicsState>(),
                                                              &replicated_motion)) {
                        CHECK(std::fabs(state.linear_velocity.x - replicated_motion.linear_velocity.x) < 0.01f);
                        CHECK(std::fabs(state.angular_velocity.z - replicated_motion.angular_velocity.z) < 0.01f);
                        CHECK(state.sleeping == replicated_motion.sleeping);
                    }
                });
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
        CHECK(client.Done() && client.Result().joined);
        CHECK(accepted > 0 && jolt_verified > 0 && saw_authoritative && sampled_visual);
        total_accepted += accepted;
        total_jolt_verified += jolt_verified;
        game.SetAuthoritativePhysicsClient(false);
        game.EndPlay();
        // Drain the old client's real UDP Leave before the next fresh join.
        for (int i = 0; i < 15; ++i) {
            server.Tick(now());
            std::this_thread::sleep_for(std::chrono::milliseconds(3));
        }
    }
    CHECK(total_accepted >= 2 && total_jolt_verified >= 2);
    CHECK(server.Stats().joins >= 2 && server.Stats().leaves >= 1);
    server.Stop();
}


AETHER_TEST(Player_RealUdpTwoCookedClientsKeepIndependentAuthoritativeJoltWorlds) {
    if (!Game::HasPhysics()) return;
    // Two actual UDP clients, each with a distinct cooked Game/World/Jolt
    // scene, observe the same dedicated-server entity and its motion updates.
    const stdfs::path dir = TestDir("UdpTwoClientGameWorlds");
    GamePackage package;
    CHECK(package.Mount(MakePak(dir, "Game.apak").string()));
    server::RegisterServerComponents();
    World server_world;
    net::NetPhysicsState motion;
    motion.linear_velocity = Vec3(1, 2, 3);
    const Entity source = server_world.CreateEntity(
        Transform{Vec3(10, 4, 0), Quaternion::Identity()}, motion);
    server::ServerConfig server_config;
    server_config.port = 0;
    server_config.lan_advertise = false;
    server_config.build_id = 123;
    server::DedicatedServer server;
    std::string error;
    if (!server.Start(server_config, server_world, &error)) {
        std::printf("    (no UDP here: %s)\n", error.c_str());
        return;
    }

    // Only client A traverses a real UDP relay. Client B uses the direct
    // socket path, so downstream loss for A must not stall B's snapshots.
    net::UdpSocket relay_a;
    CHECK(relay_a.Open(0, &error));
    if (!relay_a.IsOpen()) {
        server.Stop();
        return;
    }
    const net::Address server_endpoint = net::Address::Loopback(server.Port());
    net::Address client_a_endpoint;
    bool drop_a_downstream = false;
    u32 dropped_a_downstream = 0;
    const auto pump_a = [&] {
        net::Address from;
        std::vector<u8> packet;
        while (relay_a.Receive(from, packet)) {
            if (from == server_endpoint) {
                if (drop_a_downstream) {
                    ++dropped_a_downstream;
                } else if (client_a_endpoint.port != 0) {
                    CHECK(relay_a.Send(client_a_endpoint, std::span<const u8>(packet.data(), packet.size())));
                }
            } else {
                client_a_endpoint = from;
                CHECK(relay_a.Send(server_endpoint, std::span<const u8>(packet.data(), packet.size())));
            }
        }
    };

    Game game_a(package), game_b(package);
    CHECK(game_a.LoadStartupScene() && game_b.LoadStartupScene());
    PhysicsScene* physics_a = game_a.PhysicsQueries();
    PhysicsScene* physics_b = game_b.PhysicsQueries();
    CHECK(physics_a != nullptr && physics_b != nullptr);
    if (!physics_a || !physics_b) {
        server.Stop();
        return;
    }
    CHECK(&game_a.GetWorld() != &game_b.GetWorld());
    game_a.BeginPlay();
    game_b.BeginPlay();
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto now = [&] { return std::chrono::duration<f64>(Clock::now() - start).count(); };
    const Quaternion updated_rotation = Quaternion::FromAxisAngle(Vec3(0, 1, 0), Radians(90.0f));

    struct Probe {
        Game* game;
        PhysicsScene* physics;
        u32 accepted = 0, jolt_verified = 0;
        bool initial = false, updated = false, sampled = false;
    };
    Probe a{&game_a, physics_a}, b{&game_b, physics_b};
    server::NetClient client_a, client_b;
    const auto configure = [&](server::NetClient& client, Probe& probe) {
        CHECK(client.UseWorld(probe.game->GetWorld()));
        Probe* p = &probe;
        client.OnSnapshotApplied([p, updated_rotation](World& world) {
            CHECK(&world == &p->game->GetWorld());
            ApplyAuthoritativePhysicsSnapshot<net::NetPhysicsState>(world, *p->physics);
            ++p->accepted;
            world.ForEach<Transform, RigidBody, net::NetPhysicsState>(
                [&](Transform& transform, RigidBody& body, net::NetPhysicsState& state) {
                    CHECK(!body.body_id.IsInvalid());
                    if (body.body_id.IsInvalid()) return;
                    const Vec3 position = p->physics->Physics().GetPosition(body.body_id);
                    const Quaternion rotation = p->physics->Physics().GetRotation(body.body_id);
                    const f32 dot = rotation.x * transform.rotation.x + rotation.y * transform.rotation.y +
                                    rotation.z * transform.rotation.z + rotation.w * transform.rotation.w;
                    CHECK((position - transform.position).Length() < 0.011f);
                    CHECK(std::fabs(dot) > 0.999f);
                    CHECK(p->physics->Physics().BodyInterface().IsActive(body.body_id) != state.sleeping);
                    if (std::fabs(transform.position.x - 10.0f) < 0.01f &&
                        std::fabs(state.linear_velocity.x - 1.0f) < 0.01f && !state.sleeping)
                        p->initial = true;
                    if (std::fabs(transform.position.x - 25.0f) < 0.01f &&
                        std::fabs(transform.rotation.y - updated_rotation.y) < 0.01f &&
                        std::fabs(state.linear_velocity.x - 7.0f) < 0.01f &&
                        std::fabs(state.angular_velocity.z - 3.0f) < 0.01f && state.sleeping)
                        p->updated = true;
                    ++p->jolt_verified;
                });
            CHECK(ReconcileAuthoritativePhysicsPose<net::NetPhysicsState>(world, *p->physics) == 0);
        });
    };
    configure(client_a, a);
    configure(client_b, b);
    server::NetClientConfig cfg;
    cfg.server = net::Address::Loopback(relay_a.LocalAddress().port);
    cfg.build_id = 123;
    cfg.send_rpc = false;
    cfg.duration = 2.4;
    cfg.join_timeout = 3.0;
    cfg.name = "cooked-a";
    const bool started_a = client_a.Start(cfg, now(), &error);
    cfg.server = net::Address::Loopback(server.Port());
    cfg.name = "cooked-b";
    const bool started_b = client_b.Start(cfg, now(), &error);
    CHECK(started_a && started_b);
    if (!started_a || !started_b) {
        game_a.EndPlay();
        game_b.EndPlay();
        server.Stop();
        return;
    }
    const auto register_spawn = [](server::NetClient& client) {
        client.Replication()->OnSpawn(server::kSceneArchetype,
            [](World& world, Entity entity, const net::NetIdentity&) {
                RigidBody body;
                body.motion = BodyMotion::Dynamic;
                world.AddComponent(entity, body);
                SphereCollider sphere;
                sphere.radius = 0.5f;
                world.AddComponent(entity, sphere);
            });
    };
    register_spawn(client_a);
    register_spawn(client_b);
    net::SnapshotInterpolation visual_a(game_a.GetWorld(), *client_a.Replication());
    net::SnapshotInterpolation visual_b(game_b.GetWorld(), *client_b.Replication());
    visual_a.SetRenderOnly(true);
    visual_b.SetRenderOnly(true);
    game_a.SetAuthoritativePhysicsClient(true);
    game_b.SetAuthoritativePhysicsClient(true);
    bool moved = false;
    bool loss_started = false, loss_finished = false, a_recovered = false, b_kept_receiving = false;
    f64 loss_until = 0.0;
    u32 a_accepted_at_loss_end = 0, b_accepted_at_loss_start = 0;
    const auto sample = [](server::NetClient& client, Probe& p, net::SnapshotInterpolation& visual) {
        p.game->GetWorld().ForEach<net::NetIdentity, net::NetPhysicsState>(
            [&](const net::NetIdentity& identity, const net::NetPhysicsState& state) {
                Transform rendered;
                if (!visual.SampleRenderTransform(identity.net_id, rendered)) return;
                p.sampled = true;
                Transform authoritative;
                if (!client.Replication()->ReadReplicated(identity.net_id, GetComponentId<Transform>(),
                                                          &authoritative)) return;
                const Entity entity = client.Replication()->FindEntity(identity.net_id);
                const Transform* current = p.game->GetWorld().IsAlive(entity)
                    ? p.game->GetWorld().GetComponent<Transform>(entity) : nullptr;
                CHECK(current != nullptr);
                if (!current) return;
                CHECK((current->position - authoritative.position).Length() < 0.011f);
                net::NetPhysicsState replicated;
                if (client.Replication()->ReadReplicated(identity.net_id, GetComponentId<net::NetPhysicsState>(),
                                                         &replicated)) {
                    CHECK(std::fabs(state.linear_velocity.x - replicated.linear_velocity.x) < 0.01f);
                    CHECK(std::fabs(state.angular_velocity.z - replicated.angular_velocity.z) < 0.01f);
                    CHECK(state.sleeping == replicated.sleeping);
                }
            });
    };
    while ((!client_a.Done() || !client_b.Done()) && now() < 6.0) {
        const f64 tick_now = now();
        // Both clients first receive the updated authoritative pose. Then
        // discard only A's real server-to-client UDP datagrams for 180 ms.
        if (a.updated && b.updated && !loss_started) {
            loss_started = true;
            loss_until = tick_now + 0.18;
            b_accepted_at_loss_start = b.accepted;
        }
        drop_a_downstream = loss_started && tick_now < loss_until;
        if (loss_started && !loss_finished && !drop_a_downstream) {
            loss_finished = true;
            a_accepted_at_loss_end = a.accepted;
            b_kept_receiving = b.accepted > b_accepted_at_loss_start;
        }
        pump_a();
        server.Tick(tick_now);
        pump_a();
        client_a.Tick(tick_now);
        client_b.Tick(tick_now);
        pump_a();
        if (loss_finished && a.accepted > a_accepted_at_loss_end) a_recovered = true;
        if (a.initial && b.initial && !moved) {
            auto* transform = server_world.GetComponent<Transform>(source);
            transform->position = Vec3(25, 4, 0);
            transform->rotation = updated_rotation;
            auto* state = server_world.GetComponent<net::NetPhysicsState>(source);
            state->linear_velocity = Vec3(7, 0, 0);
            state->angular_velocity = Vec3(0, 0, 3);
            state->sleeping = true;
            moved = true;
        }
        game_a.Tick(1.0f / 60.0f);
        game_b.Tick(1.0f / 60.0f);
        visual_a.Update(now());
        visual_b.Update(now());
        sample(client_a, a, visual_a);
        sample(client_b, b, visual_b);
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
    }
    CHECK(client_a.Done() && client_b.Done());
    CHECK(client_a.Result().joined && client_b.Result().joined);
    CHECK(client_a.Result().snapshots > 0 && client_b.Result().snapshots > 0);
    CHECK(server.Stats().joins >= 2 && server.Stats().peak_players >= 2);
    CHECK(moved && a.initial && b.initial && a.updated && b.updated);
    CHECK(a.accepted > 0 && b.accepted > 0 && a.jolt_verified > 0 && b.jolt_verified > 0);
    CHECK(a.sampled && b.sampled);
    CHECK(loss_started && loss_finished && dropped_a_downstream > 0);
    CHECK(b_kept_receiving && a_recovered);
    game_a.SetAuthoritativePhysicsClient(false);
    game_b.SetAuthoritativePhysicsClient(false);
    game_a.EndPlay();
    game_b.EndPlay();
    server.Stop();
}

#endif

// The order the player runs its systems in, as a snapshot: the kit migration (Phase 37 step 4) must not change it.
// A failure prints the new order; update the golden text only when a change of order is intended.
namespace {
std::string DescribeStages(Game& game) {
    std::string out, error;
    game.Systems().Build(&error);
    if (!error.empty()) return "build failed: " + error;
    for (const SystemPhase phase : {SystemPhase::PreUpdate, SystemPhase::FixedUpdate, SystemPhase::Update, SystemPhase::LateUpdate, SystemPhase::PreRender}) {
        out += std::string(SystemPhaseName(phase)) + ":";
        for (const std::string& name : game.Systems().Order(phase)) out += " " + name;
        out += "\n";
        for (const std::vector<std::string>& level : game.Systems().Levels(phase)) {
            out += "  |";
            for (const std::string& name : level) out += " " + name;
            out += "\n";
        }
    }
    return out;
}
} // namespace


AETHER_TEST(Player_RenderPoseHierarchyIsVisualOnly) {
    World world;
    GuidIndex guids;
    const EntityGuid root_guid{1, 2};
    const Entity root = world.CreateEntity(
        IdComponent{root_guid},
        Transform{Vec3(10, 0, 0), Quaternion::Identity(), Vec3(2, 2, 2)});
    const Entity child = world.CreateEntity(
        Parent{root_guid},
        Transform{Vec3(1, 0, 0), Quaternion::Identity(), Vec3(3, 3, 3)});
    guids.Rebuild(world);

    const Mat4 original = ComputeWorldTransform(world, guids, child);
    CHECK(std::fabs(original.cols[3].x - 12.0f) < 1e-4f);
    const Mat4 sampled = ComputeRenderWorldTransform(
        world, guids, child, [&](Entity entity, Transform& pose) {
            if (entity == root) pose.position = Vec3(20, 0, 0);
            else if (entity == child) pose.position = Vec3(2, 0, 0);
            else return false;
            pose.scale = Vec3(99, 99, 99); // a sampler cannot replace authored scale
            return true;
        });
    CHECK(std::fabs(sampled.cols[3].x - 24.0f) < 1e-4f);
    CHECK(std::fabs(sampled.cols[0].x - 6.0f) < 1e-4f);
    CHECK(std::fabs(world.GetComponent<Transform>(root)->position.x - 10.0f) < 1e-4f);
    CHECK(std::fabs(world.GetComponent<Transform>(child)->position.x - 1.0f) < 1e-4f);
    const Mat4 offline = ComputeRenderWorldTransform(world, guids, child, {});
    CHECK(std::fabs(offline.cols[3].x - original.cols[3].x) < 1e-4f);
}

// The player's draw loop takes each entity's transform from a HierarchySnapshot. It has to be, bit for bit, what
// ComputeRenderWorldTransform gives, with and without a pose sampler, for a hierarchy of some size.
AETHER_TEST(Player_SnapshotTransformsMatchTheRenderPoseWalk) {
    World world;
    GuidIndex guids;
    std::vector<Entity> entities;
    u32 x = 0x7f4a7c15u;
    const auto next = [&] {
        x ^= x << 13, x ^= x >> 17, x ^= x << 5;
        return x;
    };
    const auto unit = [&] { return static_cast<f32>(next() % 2000) / 1000.0f - 1.0f; };
    for (u32 i = 0; i < 400; ++i) {
        Transform t;
        t.position = Vec3(unit() * 20, unit() * 20, unit() * 20);
        t.rotation = Quaternion::FromAxisAngle(Vec3(0, 1, 0), unit() * 3.0f);
        t.scale = Vec3(1.0f + unit() * 0.5f, 1.0f + unit() * 0.5f, 1.0f + unit() * 0.5f);
        const Entity e = world.CreateEntity(IdComponent{EntityGuid{1000 + i, 7}}, t);
        if (i > 0 && next() % 5 != 0) world.AddComponent(e, Parent{EntityGuid{1000 + next() % i, 7}});
        entities.push_back(e);
    }
    guids.Rebuild(world);
    // Moves every third entity and turns it; tries to change scale, which a sampler may not.
    u32 asked = 0;
    const HierarchySnapshot::PoseSampler sampler = [&](Entity entity, Transform& pose) {
        ++asked;
        if (entity.index % 3 != 0) return false;
        pose.position = pose.position + Vec3(0.25f, 0.5f, -0.125f);
        pose.rotation = Quaternion::FromAxisAngle(Vec3(1, 0, 0), 0.3f);
        pose.scale = Vec3(99, 99, 99);
        return true;
    };
    const HierarchySnapshot::PoseSampler none;
    HierarchySnapshot snapshot;
    for (const HierarchySnapshot::PoseSampler* active : {&sampler, &none}) {
        snapshot.Reset(world, guids, active);
        asked = 0;
        bool same = true;
        for (Entity e : entities) {
            const Mat4 expected = ComputeRenderWorldTransform(world, guids, e, *active);
            const Mat4 got = snapshot.WorldTransform(e);
            same = same && std::memcmp(&expected, &got, sizeof(Mat4)) == 0;
        }
        CHECK(same);
    }
    // The snapshot asks the sampler at most twice for an entity, not once for every chain the entity is on.
    snapshot.Reset(world, guids, &sampler);
    asked = 0;
    for (Entity e : entities) (void)snapshot.WorldTransform(e);
    CHECK(asked >= entities.size() && asked <= 2 * entities.size());
    // The second Reset above forgot the sampled poses: nothing from the first pass leaked into the pass without a sampler.
    snapshot.Reset(world, guids);
    const Mat4 plain = ComputeWorldTransform(world, guids, entities[399]);
    const Mat4 after = snapshot.WorldTransform(entities[399]);
    CHECK(std::memcmp(&plain, &after, sizeof(Mat4)) == 0);
}

// The numbers in docs/design/PERFORMANCE.md ("The player's draw loop") come from this; it does nothing unless a size is given:
//   AETHER_TEST_FILTER=Player_RenderTransformMeasure AETHER_RENDER_TRANSFORM_ENTITIES=10000 aether_tests
AETHER_TEST(Player_RenderTransformMeasure) {
    const char* text = std::getenv("AETHER_RENDER_TRANSFORM_ENTITIES");
    const u32 count = text && *text ? static_cast<u32>(std::strtoul(text, nullptr, 10)) : 0;
    if (count == 0) return;
    const std::function<bool(Entity, Transform&)> sampler = [](Entity entity, Transform& pose) {
        if (entity.index % 16 != 0) return false; // a few interpolated bodies among static ones
        pose.position = pose.position + Vec3(0.01f, 0, 0);
        return true;
    };
    const std::function<bool(Entity, Transform&)> none;
    for (const bool tree : {false, true}) {
        World world;
        GuidIndex guids;
        std::vector<Entity> entities;
        for (u32 i = 0; i < count; ++i) {
            const Entity e = world.CreateEntity(IdComponent{EntityGuid{1 + i, 9}}, Transform{Vec3(static_cast<f32>(i % 100), 0, static_cast<f32>(i / 100))});
            if (tree && i > 0) world.AddComponent(e, Parent{EntityGuid{1 + (i - 1) / 8, 9}});
            entities.push_back(e);
        }
        guids.Rebuild(world);
        HierarchySnapshot snapshot;
        for (const auto* active : {&none, &sampler}) {
            double walk = 1e30, snap = 1e30;
            f32 sum_walk = 0, sum_snap = 0;
            for (int run = 0; run < 5; ++run) {
                auto start = std::chrono::steady_clock::now();
                sum_walk = 0;
                for (Entity e : entities) sum_walk += ComputeRenderWorldTransform(world, guids, e, *active).cols[3].x;
                walk = std::min(walk, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
                start = std::chrono::steady_clock::now();
                snapshot.Reset(world, guids, active);
                sum_snap = 0;
                for (Entity e : entities) sum_snap += snapshot.WorldTransform(e).cols[3].x;
                snap = std::min(snap, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count());
            }
            CHECK(sum_walk == sum_snap);
            std::printf("%u entities, %s, %s: per-entity walk %.2f ms, snapshot %.2f ms\n", count, tree ? "one tree" : "flat",
                        *active ? "pose sampler" : "no sampler", walk, snap);
        }
    }
}

AETHER_TEST(Player_StageOrderSnapshot) {
    const stdfs::path dir = TestDir("StageOrder");
    const stdfs::path pak = MakePak(dir, "Game.apak");
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    game.Tick(1.0f / 60.0f); // builds the frame's systems
    const std::string order = DescribeStages(game);
#if defined(AETHER_KIT_INVENTORY) && defined(AETHER_KIT_INTERACTION) && defined(AETHER_KIT_QUESTS) && defined(AETHER_KIT_TIMEOFDAY) && defined(AETHER_KIT_WEATHER) && defined(AETHER_KIT_FIRE) && defined(AETHER_KIT_SPAWNER) && defined(AETHER_KIT_CHECKPOINTS) && AETHER_KIT_INVENTORY && AETHER_KIT_INTERACTION && AETHER_KIT_QUESTS && AETHER_KIT_TIMEOFDAY && AETHER_KIT_WEATHER && AETHER_KIT_FIRE && AETHER_KIT_SPAWNER && AETHER_KIT_CHECKPOINTS
    const std::string golden =
        "PreUpdate:\n"
        "FixedUpdate: Player.Physics Player.Physics2D Player.FixedUpdate\n"
        "  | Player.Physics\n"
        "  | Player.Physics2D\n"
        "  | Player.FixedUpdate\n"
        "Update: Player.Update Player.Sequencer Player.TimeOfDay Player.Weather Player.Fire Player.Spawner Player.Checkpoints Player.Animation Player.Audio Player.Save Player.Effects Player.Particles Player.Abilities Player.Inventory Player.Interaction Player.Attributes Player.Quests Player.Scripting Player.SpriteAnimation\n"
        "  | Player.Update\n"
        "  | Player.Sequencer Player.TimeOfDay Player.Weather Player.Fire Player.Spawner Player.Checkpoints\n"
        "  | Player.Animation Player.Audio Player.Save Player.Effects\n"
        "  | Player.Particles Player.Abilities Player.Inventory Player.Interaction Player.Attributes\n"
        "  | Player.Quests\n"
        "  | Player.Scripting\n"
        "  | Player.SpriteAnimation\n"
        "LateUpdate: Player.LateUpdate\n"
        "  | Player.LateUpdate\n"
        "PreRender:\n";
    if (order != golden) std::printf("  stage order is now:\n%s", order.c_str());
    CHECK(order == golden);
#else
    CHECK(order.find("Player.Scripting") != std::string::npos);
#endif
}

// BuildNormalTransform used to invert the whole 4x4 (Mat4::TryInverse) and transpose its upper 3x3; it now takes the linear part's
// inverse transpose from its cofactors. Same answer, for the matrices a model gets and for the ones that are refused.
AETHER_TEST(Player_NormalTransformMatchesTheGeneralInverse) {
    const auto reference = [](const Mat4& model) {
        Mat4 inverse;
        if (!model.TryInverse(inverse)) return Mat4::Identity();
        Mat4 normal;
        normal.cols[0] = Vec4(inverse.cols[0].x, inverse.cols[1].x, inverse.cols[2].x, 0.0f);
        normal.cols[1] = Vec4(inverse.cols[0].y, inverse.cols[1].y, inverse.cols[2].y, 0.0f);
        normal.cols[2] = Vec4(inverse.cols[0].z, inverse.cols[1].z, inverse.cols[2].z, 0.0f);
        normal.cols[3] = Vec4(0.0f, 0.0f, 0.0f, 1.0f);
        return normal;
    };
    const auto close = [](const Mat4& a, const Mat4& b, f32 relative) {
        for (int c = 0; c < 4; ++c) {
            const f32 x[4] = {a.cols[c].x, a.cols[c].y, a.cols[c].z, a.cols[c].w};
            const f32 y[4] = {b.cols[c].x, b.cols[c].y, b.cols[c].z, b.cols[c].w};
            for (int i = 0; i < 4; ++i) {
                if (std::fabs(x[i] - y[i]) > relative * std::max({1.0f, std::fabs(x[i]), std::fabs(y[i])})) return false;
            }
        }
        return true;
    };
    u32 state = 0x51ed270bu;
    const auto next = [&] {
        state ^= state << 13, state ^= state >> 17, state ^= state << 5;
        return static_cast<f32>(state % 20001) / 10000.0f - 1.0f; // -1 .. 1
    };
    u32 mirrored = 0, tiny = 0, huge = 0;
    for (int i = 0; i < 2000; ++i) {
        Transform t;
        t.position = Vec3(next() * 100.0f, next() * 100.0f, next() * 100.0f);
        t.rotation = Quaternion::FromAxisAngle(Vec3(next(), next() + 1.5f, next()).Normalized(), next() * 3.1f);
        f32 s[3] = {1.0f + next() * 0.9f, 1.0f + next() * 0.9f, 1.0f + next() * 0.9f};
        if (i % 7 == 0) s[0] = -s[0], ++mirrored;                              // a mirrored model
        if (i % 11 == 0) s[1] *= 1e-3f, ++tiny;                                // a squashed one
        if (i % 13 == 0) s[2] *= 1e3f, ++huge;                                 // and a stretched one
        t.scale = Vec3(s[0], s[1], s[2]);
        const Mat4 model = LocalTransformMatrix(t);
        CHECK(close(BuildNormalTransform(model), reference(model), 2e-5f));
    }
    CHECK(mirrored > 100 && tiny > 100 && huge > 100);
    // What the matrix is for: a normal comes out perpendicular to the surface it was perpendicular to, however it is scaled.
    Transform squash;
    squash.scale = Vec3(4.0f, 0.5f, 1.0f);
    squash.rotation = Quaternion::FromAxisAngle(Vec3(0, 0, 1), 0.6f);
    const Mat4 model = LocalTransformMatrix(squash);
    const Mat4 normal = BuildNormalTransform(model);
    const Vec3 tangent = Vec3(1, 1, 0) * 1.0f; // lies in the surface whose normal is (1, -1, 0)
    const Vec4 t_world = model * Vec4(tangent.x, tangent.y, tangent.z, 0.0f);
    const Vec4 n_world = normal * Vec4(1.0f, -1.0f, 0.0f, 0.0f);
    CHECK(std::fabs(t_world.x * n_world.x + t_world.y * n_world.y + t_world.z * n_world.z) < 1e-4f);

    // Refused as before: a zero scale on an axis, a non-finite entry. Not affine: the general path.
    Transform flat;
    flat.scale = Vec3(1.0f, 0.0f, 1.0f);
    CHECK(close(BuildNormalTransform(LocalTransformMatrix(flat)), Mat4::Identity(), 0.0f));
    Mat4 broken = LocalTransformMatrix(Transform{});
    broken.cols[1].y = std::numeric_limits<f32>::quiet_NaN();
    CHECK(close(BuildNormalTransform(broken), Mat4::Identity(), 0.0f));
    Mat4 projective = LocalTransformMatrix(Transform{});
    projective.cols[0].w = 0.25f;
    CHECK(close(BuildNormalTransform(projective), reference(projective), 1e-6f));
}

// The host's backend, not the headless scratch mixer, must receive audio in both scenes.
AETHER_TEST(Player_SceneTransitionKeepsHostAudioOutput) {
    const auto dir = TestDir("SceneTransitionKeepsHostAudioOutput");
    AudioSource source;
    source.cue = "Audio/next.acue";
    source.auto_play = true;
    const json next = {{"$type", "Scene"}, {"$version", 1}, {"entities", json::array({
        {{"components", {{"Transform", Transform3(0, 0, 0)}, {"AudioSource", reflect::ToJson(source)},
                          {"AudioListener", reflect::ToJson(AudioListener{})}}}}
    })}};
    audio::SoundCue cue;
    cue.name = "Next Tone";
    cue.root = 1;
    audio::CueNode wave;
    wave.id = 1;
    wave.sound = "Audio/next.wav";
    cue.nodes.push_back(wave);
    const auto wav = audio::EncodeWav(audio::GenerateTone(660, 2));
    const auto pak = MakeAudioPak(dir, false, false, false, {
        {"Scenes/next.ascene", "Scene", assets::NewAssetGuid(), next.dump()},
        {"Scenes/broken.ascene", "Scene", assets::NewAssetGuid(), "{not a scene"},
        {"Audio/next.acue", "SoundCue", assets::NewAssetGuid(), audio::SaveCue(cue)},
        {"Audio/next.wav", "Wav", assets::NewAssetGuid(),
         std::string(reinterpret_cast<const char*>(wav.data()), wav.size())}
    });
    GamePackage package;
    std::string error;
    CHECK(package.Mount(pak.string(), 0, &error));
    CHECK(package.LoadManifest(&error));
    {
        Game silent(package);
        CHECK(silent.LoadStartupScene(&error));
        silent.BeginPlay();
        CHECK(silent.RequestScene("Scenes/next.ascene"));
        silent.Tick(1.0f / 60.0f);
        CHECK(silent.SceneName() == "Scenes/next.ascene");
        CHECK(!silent.AudioSystem()->GetMixer().Threaded());
    }
    Game game(package);
    CHECK(game.LoadStartupScene(&error));
    struct CaptureBackend final : audio::AudioBackend {
        explicit CaptureBackend(std::shared_ptr<audio::NullBackend> sink) : sink(std::move(sink)) {}
        ~CaptureBackend() override { Stop(); }
        const char* Name() const override { return sink->Name(); }
        bool Start(const audio::BackendConfig& cfg, audio::RenderCallback cb, std::string* error) override {
            return sink->Start(cfg, std::move(cb), error);
        }
        void Stop() override { sink->Stop(); }
        bool Running() const override { return sink->Running(); }
        std::shared_ptr<audio::NullBackend> sink;
    };
    auto sink = std::make_shared<audio::NullBackend>(false, true);
    CHECK(game.StartAudioOutputWithBackend(std::make_unique<CaptureBackend>(sink), &error));
    game.BeginPlay();
    game.Tick(1.0f / 60.0f);
    const auto frequency = [](const std::vector<f32>& pcm) -> f32 {
        constexpr usize samples = 4800 * 2;
        if (pcm.size() < samples) return 0.0f;
        int rising = 0;
        for (usize i = pcm.size() - samples + 2; i < pcm.size(); i += 2) {
            if (pcm[i - 2] <= 0 && pcm[i] > 0) ++rising;
        }
        return rising * 10.0f;
    };
    CHECK(sink->Pump(4800));
    CHECK(std::abs(frequency(sink->Captured()) - 440.0f) <= 20.0f);
    CHECK(game.RequestScene("Scenes/broken.ascene"));
    game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/start.ascene");
    CHECK(sink->Pump(480));
    CHECK(game.RequestScene("Scenes/next.ascene"));
    game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/next.ascene");
    CHECK(game.IsPlaying());
    if (!game.AudioSystem()->GetMixer().Threaded()) {
        CHECK(false && "scene replacement dropped host audio output");
        return;
    }
    CHECK(sink->Pump(4800));
    CHECK(std::abs(frequency(sink->Captured()) - 660.0f) <= 20.0f);

    platform::MockLifecycleBackend lifecycle(game.Platform());
    lifecycle.InjectSuspend();
    CHECK(!sink->Running());
    CHECK(game.RequestScene("Scenes/start.ascene"));
    game.Tick(1.0f / 60.0f);
    CHECK(game.SceneName() == "Scenes/start.ascene");
    CHECK(!game.AudioSystem()->GetMixer().Threaded());
    lifecycle.InjectResume();
    CHECK(game.AudioSystem()->GetMixer().Threaded());
    CHECK(sink->Pump(4800));
}

AETHER_TEST(PlayerSubtitleHud_KeepsWrappedDialogueInsideShortViewport) {
    aether::ui::BuiltinFont font;
    aether::ui::DrawList list;
    constexpr std::string_view line = "This installation was sacrificed to preserve the life of everyone on the planet.";
    aether::player::DrawSubtitle(list, font, line, "AETHER", 320.0f, 180.0f);
    bool speaker_visible = false;
    size_t body_glyphs = 0;
    float first_body_y = 180.0f, last_body_y = 0.0f;
    for (const auto& quad : list.quads) {
        AETHER_CHECK(quad.rect.x >= 0.0f && quad.rect.Right() <= 320.0f);
        AETHER_CHECK(quad.rect.y >= 0.0f && quad.rect.Bottom() <= 180.0f);
        speaker_visible |= quad.color.b > quad.color.r;
        if (quad.color.r == 1.0f) {
            ++body_glyphs;
            first_body_y = std::min(first_body_y, quad.rect.y);
            last_body_y = std::max(last_body_y, quad.rect.y);
        }
    }
    AETHER_CHECK(speaker_visible);
    AETHER_CHECK(body_glyphs == static_cast<size_t>(std::count_if(line.begin(), line.end(), [](char ch) { return ch != ' '; })));
    AETHER_CHECK(last_body_y - first_body_y > font.LineHeight(17.0f));
}

AETHER_TEST(PlayerSubtitleHud_EmptyAndStandardDesktop) {
    aether::ui::BuiltinFont font;
    aether::ui::DrawList list;
    aether::player::DrawSubtitle(list, font, "", "AETHER", 960.0f, 540.0f);
    AETHER_CHECK(list.quads.empty());
    aether::player::DrawSubtitle(list, font, "Dialogue without a speaker.", "", 960.0f, 540.0f);
    AETHER_CHECK(list.quads.size() > 1);
    const auto& panel = list.quads.front().rect;
    AETHER_CHECK(panel.x == 120.0f && panel.w == 720.0f && panel.h == 54.0f);
    AETHER_CHECK(panel.y == 540.0f * 0.88f);
    for (size_t i = 1; i < list.quads.size(); ++i) {
        const auto& quad = list.quads[i];
        AETHER_CHECK(quad.color.r == 1.0f);
        AETHER_CHECK(quad.rect.y >= panel.y && quad.rect.Bottom() <= panel.Bottom());
    }
}

AETHER_TEST(PlayerPauseMenuLayout_ShowsSixRowsAndFooterAt320By180) {
    using namespace aether;
    const player::PauseMenuLayout menu(320.0f, 180.0f);
    AETHER_CHECK(menu.Compact());
    AETHER_CHECK(menu.panel.x > 0.0f && menu.panel.Right() < 320.0f);
    AETHER_CHECK(menu.panel.y > 0.0f && menu.panel.Bottom() < 180.0f);

    const ui::BuiltinFont font;
    const ui::Color pale{1, 1, 1, 1};
    constexpr std::string_view rows[] = {"RESUME", "AUDIO SETTINGS", "CONTROLS", "LOAD CHECKPOINT", "NEW GAME", "QUIT"};
    f32 previous_bottom = 0.0f;
    for (int i = 0; i < 7; ++i) {
        ui::DrawList list;
        const std::string_view value = i < 6 ? rows[i] : "ARROWS SELECT   ENTER CONFIRM   ESC BACK";
        menu.Text(list, font, value, i < 6 ? 34.0f : 24.0f, i < 6 ? 70.0f + i * 37.0f : 344.0f,
                  i < 6 ? 17.0f : 12.0f, pale, i < 6 ? 410.0f : 435.0f);
        AETHER_CHECK(list.quads.size() == static_cast<size_t>(std::count_if(value.begin(), value.end(), [](char ch) { return ch != ' '; })));
        f32 bottom = previous_bottom;
        for (const auto& quad : list.quads) {
            AETHER_CHECK(quad.rect.x >= menu.panel.x && quad.rect.Right() <= menu.panel.Right());
            AETHER_CHECK(quad.rect.y >= previous_bottom && quad.rect.Bottom() <= menu.panel.Bottom());
            bottom = std::max(bottom, quad.rect.Bottom());
        }
        previous_bottom = bottom;
    }
}

AETHER_TEST(PlayerPauseMenuLayout_PreservesDesktopGeometryAndFitsNarrowAndShortViews) {
    using namespace aether;
    const player::PauseMenuLayout standard(960.0f, 540.0f);
    AETHER_CHECK(!standard.Compact());
    const auto row = standard.Place(20, 66, 440, 33);
    AETHER_CHECK(row.x == 260.0f && row.y == 146.0f && row.w == 440.0f && row.h == 33.0f);
    for (const auto size : {ui::Vec2{64, 64}, ui::Vec2{240, 540}, ui::Vec2{960, 240}}) {
        const player::PauseMenuLayout menu(size.x, size.y);
        AETHER_CHECK(menu.Compact());
        AETHER_CHECK(menu.panel.x >= 0 && menu.panel.Right() <= size.x);
        AETHER_CHECK(menu.panel.y >= 0 && menu.panel.Bottom() <= size.y);
    }
}
