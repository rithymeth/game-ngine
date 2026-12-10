#include "aether/cook/cooker.h"
#include "aether/core/log.h"
#include "aether/core/version.h"
#include "aether/pak/pak.h"
#include "aether/player/game.h"
#include "aether/plugin/package.h"
#include "aether/plugin/plugin.h"
#include "aether/project/project.h"
#include "aether/reflection/serialize.h"
#include "aether/scene/gameplay.h"
#include "test_framework.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

// Phase 26 step 1: plugin descriptors, discovery, resolution, modules, and
// plugins through the cook into the player.

using namespace aether;
using namespace aether::plugin;
namespace stdfs = std::filesystem;
using nlohmann::json;

#define CHECK(...) AETHER_CHECK((__VA_ARGS__))

namespace {

stdfs::path Dir(const std::string& name) {
    const stdfs::path dir = stdfs::temp_directory_path() / "aether_plugin_tests" / name;
    stdfs::remove_all(dir);
    stdfs::create_directories(dir);
    return dir;
}

PluginDescriptor Desc(const std::string& name, std::vector<PluginDependency> deps = {}, std::vector<ModuleDesc> modules = {}) {
    PluginDescriptor d;
    d.name = name;
    d.dependencies = std::move(deps);
    d.modules = std::move(modules);
    return d;
}

void Install(const stdfs::path& root, const PluginDescriptor& d) {
    AETHER_CHECK(SavePluginDescriptor(root / d.name / (d.name + kPluginExtension), d));
}

bool Has(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

std::vector<std::string> EnabledNames(const PluginManager& m) {
    std::vector<std::string> names;
    for (const PluginInfo* p : m.Enabled()) names.push_back(p->descriptor.name);
    return names;
}

// Test modules that record what happens to them.
std::vector<std::string>* g_events = nullptr;
class RecordingModule : public IModule {
public:
    explicit RecordingModule(std::string name) : name_(std::move(name)) {}
    void Startup(const ModuleContext& c) override {
        if (g_events) g_events->push_back("start " + name_ + (c.plugin ? " of " + c.plugin->name : ""));
    }
    void Shutdown() override {
        if (g_events) g_events->push_back("stop " + name_);
    }

private:
    std::string name_;
};

void RegisterRecording(const std::string& name) {
    AETHER_CHECK(ModuleRegistry::Get().Register(name, [name] { return std::make_unique<RecordingModule>(name); }));
}

} // namespace

AETHER_TEST(Plugin_DescriptorsAndVersions) {
    const stdfs::path dir = Dir("Descriptors");
    PluginDescriptor d = Desc("Coins", {{"Physics", "1.2", false}}, {{"Coins", ModuleType::Runtime, LoadingPhase::PostDefault},
                                                                       {"CoinsEditor", ModuleType::Editor, LoadingPhase::Default}});
    d.version = "2.1.0";
    d.description = "Collectable coins";
    d.has_content = true;
    std::string error;
    CHECK(SavePluginDescriptor(dir / "Coins.aplugin", d, &error));
    PluginDescriptor back;
    CHECK(LoadPluginDescriptor(dir / "Coins.aplugin", back, &error));
    CHECK(back.name == "Coins" && back.friendly_name == "Coins" && back.version == "2.1.0" && back.has_content);
    CHECK(back.dependencies.size() == 1 && back.dependencies[0].min_version == "1.2");
    CHECK(back.modules.size() == 2 && back.modules[1].type == ModuleType::Editor && back.modules[0].phase == LoadingPhase::PostDefault);

    std::ofstream(dir / "bad.aplugin") << R"({"$type": "Scene"})";
    CHECK(!LoadPluginDescriptor(dir / "bad.aplugin", back, &error) && error.find("isn't a plugin") != std::string::npos);
    PluginDescriptor bad = Desc("9lives");
    CHECK(SavePluginDescriptor(dir / "x.aplugin", bad));
    CHECK(!LoadPluginDescriptor(dir / "x.aplugin", back, &error) && error.find("valid plugin name") != std::string::npos);

    CHECK(IsValidPluginName("My_Plugin2") && !IsValidPluginName("") && !IsValidPluginName("a-b") && !IsValidPluginName("_x"));
    CHECK(CompareVersions("1.10.0", "1.9") > 0 && CompareVersions("1.0", "1.0.0") == 0 && CompareVersions("0.7", "0.12") < 0);

    PluginDescriptor made;
    stdfs::path file;
    CHECK(CreatePluginScaffold(dir, "Weather", &file, &error) && LoadPluginDescriptor(file, made));
    // Content only by default: a plugin with no code declares no module (it would be "not built into this player" at every launch).
    CHECK(made.has_content && made.modules.empty() && stdfs::is_directory(dir / "Weather/Content"));
    PluginDescriptor coded;
    stdfs::path coded_file;
    CHECK(CreatePluginScaffold(dir, "Coded", &coded_file, &error, /*with_module=*/true) && LoadPluginDescriptor(coded_file, coded));
    CHECK(coded.modules.size() == 1 && coded.modules[0].name == "Coded" && coded.modules[0].type == ModuleType::Runtime);
    CHECK(!CreatePluginScaffold(dir, "Weather", nullptr, &error) && error.find("already exists") != std::string::npos);
    CHECK(!CreatePluginScaffold(dir, "no way", nullptr, &error));
}

AETHER_TEST(Plugin_DiscoveryAndResolution) {
    const stdfs::path engine = Dir("Resolve/Engine"), project = Dir("Resolve/Project");
    PluginDescriptor core = Desc("Core");
    core.enabled_by_default = true;
    Install(engine, core);
    Install(engine, Desc("Water", {{"Core", "", false}}));
    PluginDescriptor engine_boats = Desc("Boats", {{"Water", "", false}});
    engine_boats.version = "1.0";
    Install(engine, engine_boats);
    PluginDescriptor project_boats = Desc("Boats", {{"Water", "", false}, {"Sails", "", true}});
    project_boats.version = "2.0";
    Install(project, project_boats); // replaces the engine's
    // A misnamed one and an unreadable one are skipped with warnings.
    stdfs::create_directories(project / "Wrong");
    CHECK(SavePluginDescriptor(project / "Wrong/Wrong.aplugin", Desc("Other")));
    stdfs::create_directories(project / "Broken");
    std::ofstream(project / "Broken/Broken.aplugin") << "{";

    PluginManager m;
    m.AddSearchPath(engine, PluginSource::Engine);
    m.AddSearchPath(project, PluginSource::Project);
    const std::vector<std::string> warnings = m.Discover();
    CHECK(warnings.size() == 2 && m.Plugins().size() == 3);
    CHECK(m.Find("Boats")->descriptor.version == "2.0" && m.Find("Boats")->source == PluginSource::Project);

    std::string error;
    std::vector<std::string> notes;
    CHECK(m.Resolve({"Boats"}, &error, &notes));
    CHECK(EnabledNames(m) == (std::vector<std::string>{"Core", "Water", "Boats"})); // dependencies first
    CHECK(m.Find("Water")->enabled_reason == "needed by Boats" && m.Find("Core")->enabled_reason == "default");
    CHECK(notes.size() == 1 && notes[0].find("Sails") != std::string::npos); // the optional one
    CHECK(m.Resolve({}, &error) && EnabledNames(m) == std::vector<std::string>{"Core"});
    CHECK(!m.Resolve({"Rafts"}, &error) && error.find("isn't installed") != std::string::npos);

    // A too-old dependency, a newer engine, and a cycle.
    const stdfs::path more = Dir("Resolve/More");
    Install(more, Desc("Old"));
    Install(more, Desc("NeedsNew", {{"Old", "3.0", false}}));
    PluginDescriptor future = Desc("Future");
    future.engine_version = "99.0";
    Install(more, future);
    Install(more, Desc("A", {{"B", "", false}}));
    Install(more, Desc("B", {{"C", "", false}}));
    Install(more, Desc("C", {{"A", "", false}}));
    PluginManager n;
    n.AddSearchPath(more, PluginSource::Project);
    n.Discover();
    CHECK(!n.Resolve({"NeedsNew"}, &error) && error.find("3.0 or newer; 1.0.0 is installed") != std::string::npos);
    CHECK(!n.Resolve({"Future"}, &error) && error.find("needs engine 99.0") != std::string::npos);
    CHECK(!n.Resolve({"A"}, &error) && error.find("cycle: A -> B -> C -> A") != std::string::npos);
    CHECK(n.Enabled().empty());
}

AETHER_TEST(Plugin_DiscoveryAndContentMountsRejectSymlinks) {
    const stdfs::path root = Dir("Symlinks/Search");
    const stdfs::path outside = Dir("Symlinks/Outside");
    std::error_code ec;

    // A symlinked plugin folder could otherwise load a descriptor and content
    // outside the configured plugin search root.
    Install(outside, Desc("Linked"));
    stdfs::create_directory_symlink(outside / "Linked", root / "Linked", ec);
    const bool plugin_link_created = !ec;

    // A symlinked descriptor can make a plugin folder load metadata from
    // another location even though the plugin folder itself is ordinary.
    PluginDescriptor external_descriptor = Desc("DescriptorLink");
    const stdfs::path outside_descriptor = outside / "DescriptorLink.aplugin";
    CHECK(SavePluginDescriptor(outside_descriptor, external_descriptor));
    stdfs::create_directories(root / "DescriptorLink");
    ec.clear();
    stdfs::create_symlink(outside_descriptor, root / "DescriptorLink/DescriptorLink.aplugin", ec);
    const bool descriptor_link_created = !ec;

    // Content is mounted from the source tree into the cooked VFS. A symlink
    // here must not pull arbitrary host files into that package.
    PluginDescriptor mounted = Desc("Mounted");
    mounted.has_content = true;
    CHECK(SavePluginDescriptor(root / "Mounted/Mounted.aplugin", mounted));
    ec.clear();
    stdfs::create_directory_symlink(outside, root / "Mounted/Content", ec);
    const bool content_link_created = !ec;

    PluginManager manager;
    manager.AddSearchPath(root, PluginSource::Project);
    manager.Discover();
    if (plugin_link_created) CHECK(manager.Find("Linked") == nullptr);
    if (descriptor_link_created) CHECK(manager.Find("DescriptorLink") == nullptr);
    if (content_link_created) {
        CHECK(manager.Find("Mounted") != nullptr);
        CHECK(manager.Resolve({"Mounted"}));
        CHECK(manager.ContentMounts().empty());
    }

    // Windows may disable symlink creation on local machines. The Linux and
    // macOS lanes that exercised these assertions are disabled since #954, so
    // they are skipped unless the OS permits the links.
    (void)plugin_link_created;
    (void)descriptor_link_created;
    (void)content_link_created;
}

AETHER_TEST(Plugin_ModulesStartInOrderAndStop) {
    const stdfs::path root = Dir("Modules");
    Install(root, Desc("Base", {}, {{"TBase", ModuleType::Runtime, LoadingPhase::Default}}));
    Install(root, Desc("Early", {}, {{"TEarly", ModuleType::Runtime, LoadingPhase::PreDefault}}));
    Install(root, Desc("Game", {{"Base", "", false}, {"Early", "", false}},
                       {{"TGame", ModuleType::Runtime, LoadingPhase::Default},
                        {"TGameEditor", ModuleType::Editor, LoadingPhase::PostDefault},
                        {"TMissing", ModuleType::Runtime, LoadingPhase::Default}}));
    for (const char* name : {"TBase", "TEarly", "TGame", "TGameEditor"}) RegisterRecording(name);
    CHECK(!ModuleRegistry::Get().Register("TBase", [] { return std::make_unique<RecordingModule>("x"); }));

    std::vector<std::string> events;
    g_events = &events;
    {
        PluginManager m;
        m.AddSearchPath(root, PluginSource::Project);
        m.Discover();
        CHECK(m.Resolve({"Game"}));
        CHECK(m.ModuleOrder(true, false) == (std::vector<std::string>{"TEarly", "TBase", "TGame", "TMissing"}));
        CHECK(m.ModuleOrder(true, true).back() == "TGameEditor");
        const std::vector<std::string> warnings = m.StartModules(true, false); // a game: no editor modules
        CHECK(warnings.size() == 1 && warnings[0].find("TMissing") != std::string::npos);
        CHECK(events == (std::vector<std::string>{"start TEarly of Early", "start TBase of Base", "start TGame of Game"}));
        CHECK(m.StartModules(true, true).size() == 1 && events.back() == "start TGameEditor of Game"); // only the new one
        events.clear();
    } // the manager shuts its modules down, last first
    CHECK(events == (std::vector<std::string>{"stop TGameEditor", "stop TGame", "stop TBase", "stop TEarly"}));
    g_events = nullptr;
    for (const char* name : {"TBase", "TEarly", "TGame", "TGameEditor"}) ModuleRegistry::Get().UnregisterForTesting(name);
}

AETHER_TEST(Plugin_TheEnginesModulesArePlugins) {
    const stdfs::path dir = PluginManager::EnginePluginsDir();
    CHECK(!dir.empty());
    PluginManager m;
    m.AddSearchPath(dir, PluginSource::Engine);
    CHECK(m.Discover().empty());
    // Every optional module of the engine is a plugin, on by default; a genre kit needs the Gameplay module under it.
    const std::vector<std::string> engine_plugins = {"Physics", "Audio", "Navigation", "AI", "Networking", "Animation", "UI", "VFX", "Sprite2D",
                                                      "Sequencer", "Streaming", "Gameplay", "Inventory", "Interaction", "Blueprint", "Renderer", "Quests", "Crafting", "Dialogue", "TimeOfDay", "Achievements", "Spawner", "Checkpoints", "Loot", "ForceFields", "Destruction", "Vehicles", "Ropes", "Water", "Fire", "Weather"};
    for (const std::string& name : engine_plugins) {
        CHECK(m.Find(name) != nullptr && m.Find(name)->descriptor.enabled_by_default);
    }
    CHECK(m.Resolve({}));
    const std::vector<std::string> on = EnabledNames(m);
    CHECK(on.size() == engine_plugins.size());
    const auto position = [&](const char* name) { return std::find(on.begin(), on.end(), name) - on.begin(); };
    CHECK(position("Navigation") < position("AI"));
    CHECK(position("Inventory") < position("Crafting"));
    CHECK(position("Inventory") < position("Loot"));
    CHECK(position("Physics") < position("ForceFields"));
    CHECK(position("Physics") < position("Destruction"));
    CHECK(position("Physics") < position("Vehicles"));
    CHECK(position("Physics") < position("Ropes"));
    CHECK(position("Physics") < position("Water"));
    CHECK(position("VFX") < position("Fire") && position("Renderer") < position("Fire"));
    for (const char* kit : {"Inventory", "Interaction", "Quests", "Crafting", "Loot"}) CHECK(position("Gameplay") < position(kit)); // dependencies start first
    // The descriptors remain visible even when physics and its dependent kits were not built.
    const std::vector<std::string> physics_plugins = {"Physics", "ForceFields", "Destruction", "Vehicles", "Ropes", "Water"};
    constexpr bool has_physics = AETHER_TEST_HAS_PHYSICS != 0;
    for (const std::string& name : engine_plugins) {
        const bool needs_physics = std::find(physics_plugins.begin(), physics_plugins.end(), name) != physics_plugins.end();
        CHECK(ModuleRegistry::Get().Has(name) == (has_physics || !needs_physics));
    }
    const std::vector<std::string> warnings = m.StartModules(true, false);
    CHECK(warnings.size() == (has_physics ? 0u : physics_plugins.size()));
    if (!has_physics) {
        for (const std::string& name : physics_plugins) {
            CHECK(std::any_of(warnings.begin(), warnings.end(), [&](const std::string& warning) {
                return warning.find("module '" + name + "'") != std::string::npos;
            }));
        }
    }
    // Starting the modules registers exactly the components this build can load.
    for (const char* component : {"Animator", "WidgetComponent", "ParticleSystem", "Sprite", "SequenceComponent", "StreamingSource",
                                  "AttributeSet", "Inventory", "Interactable", "QuestLog", "BlueprintInstance", "PointLight", "Flammable"}) {
        CHECK(FindComponentIdByName(component) != kInvalidComponentId);
    }
    for (const char* component : {"ForceField", "Destructible", "Debris", "Vehicle", "VehicleInput", "VehicleState",
                                  "Rope", "RopeSegment", "WaterSurface", "Floater", "Boat"}) {
        CHECK((FindComponentIdByName(component) != kInvalidComponentId) == has_physics);
    }
}

AETHER_TEST(Plugin_ThroughTheCookIntoThePlayer) {
    const stdfs::path parent = Dir("Cooked");
    ProjectPaths paths;
    std::string error;
    CHECK(CreateProject(parent, "Coinland", &paths, &error));
    Tags tags;
    tags.names = {"Start"};
    const json scene = {{"$type", "Scene"}, {"$version", 1},
                        {"entities", json::array({{{"components", {{"Tags", reflect::ToJson(tags)}}}}})}};
    stdfs::create_directories(paths.content / "Scenes");
    std::ofstream(paths.content / "Scenes/main.ascene") << scene.dump();
    // A project plugin with a module and content.
    stdfs::path file;
    CHECK(CreatePluginScaffold(paths.root / "Plugins", "Coins", &file, &error, /*with_module=*/true));
    PluginDescriptor coins;
    CHECK(LoadPluginDescriptor(file, coins));
    coins.dependencies.push_back({"Audio", "1.0", false});
    CHECK(SavePluginDescriptor(file, coins));
    std::ofstream(paths.root / "Plugins/Coins/Content/coin.txt") << "shiny";
    ProjectSettings settings;
    CHECK(LoadProject(paths.file, settings, &error));
    settings.startup_scene = "Scenes/main.ascene";
    settings.plugins = {"Coins"};
    CHECK(SaveProject(paths.file, settings, &error));

    cook::CookOptions options;
    options.project_file = paths.file;
    options.output_dir = parent / "Paks";
    const cook::CookReport report = cook::Cook(options);
    CHECK(report.ok && Has(report.plugins, "Coins") && Has(report.plugins, "Audio"));
    CHECK(report.modules.back() == "Coins"); // a Default module after the engine's PreDefault ones

    // A plugin the project needs, uninstalled: the cook says so.
    settings.plugins = {"Coins", "Missing"};
    CHECK(SaveProject(paths.file, settings, &error));
    const cook::CookReport broken = cook::Cook(options);
    CHECK(!broken.ok && broken.error.find("'Missing'") != std::string::npos);

    std::vector<std::string> events;
    g_events = &events;
    RegisterRecording("Coins");
    {
        player::GamePackage package;
        CHECK(package.Mount(report.pak_file.string()) && package.LoadManifest(&error));
        CHECK(package.Manifest().modules == report.modules && Has(package.Manifest().plugins, "Coins"));
        std::string text;
        CHECK(package.Files().ReadText("Content/Plugins/Coins/coin.txt", text) && text == "shiny");
        player::Game game(package);
        CHECK(game.LoadStartupScene(&error));
        CHECK(Has(game.StartedModules(), "Coins") && Has(game.StartedModules(), "Audio"));
        CHECK(events == std::vector<std::string>{"start Coins"});
    }
    CHECK(events.back() == "stop Coins");
    g_events = nullptr;
    ModuleRegistry::Get().UnregisterForTesting("Coins");
}

// What a newcomer's first plugin does: a scaffold with no code, a script in its Content, enabled in the project. It cooks, its
// content ships under Plugins/<name>/, and the player starts without a warning about a module it was never going to have.
AETHER_TEST(Plugin_AContentOnlyPluginRunsWithoutWarnings) {
    const stdfs::path parent = Dir("ContentOnly");
    ProjectPaths paths;
    std::string error;
    CHECK(CreateProject(parent, "Plain", &paths, &error));
    Tags tags;
    tags.names = {"Start"};
    const json scene = {{"$type", "Scene"}, {"$version", 1},
                        {"entities", json::array({{{"components", {{"Tags", reflect::ToJson(tags)}}}}})}};
    stdfs::create_directories(paths.content / "Scenes");
    std::ofstream(paths.content / "Scenes/main.ascene") << scene.dump();
    stdfs::path file;
    CHECK(CreatePluginScaffold(paths.root / "Plugins", "Notes", &file, &error));
    std::ofstream(paths.root / "Plugins/Notes/Content/readme.txt") << "hello";
    ProjectSettings settings;
    CHECK(LoadProject(paths.file, settings, &error));
    settings.startup_scene = "Scenes/main.ascene";
    settings.plugins = {"Notes"};
    CHECK(SaveProject(paths.file, settings, &error));

    cook::CookOptions options;
    options.project_file = paths.file;
    options.output_dir = parent / "Paks";
    const cook::CookReport report = cook::Cook(options);
    CHECK(report.ok && Has(report.plugins, "Notes") && !Has(report.modules, "Notes"));
    player::GamePackage package;
    CHECK(package.Mount(report.pak_file.string()) && package.LoadManifest(&error));
    std::string text;
    CHECK(package.Files().ReadText("Content/Plugins/Notes/readme.txt", text) && text == "hello");
    // The player reports a module it cannot find by logging it, so listen to the log while the scene loads.
    std::vector<std::string> not_built;
    const int sink = Logger::Instance().AddSink([&](const LogLine& line) {
        if (line.message.find("isn't built into this player") != std::string::npos) not_built.push_back(line.message);
    });
    {
        player::Game game(package);
        CHECK(game.LoadStartupScene(&error));
        CHECK(!Has(game.StartedModules(), "Notes"));
    }
    Logger::Instance().RemoveSink(sink);
    for (const std::string& line : not_built) CHECK(line.find("Notes") == std::string::npos);

    // The same project with the scaffold that declares a module nobody built: the warning is exactly what the log says.
    settings.plugins = {"Notes"};
    CHECK(SaveProject(paths.file, settings, &error));
    PluginDescriptor declared;
    CHECK(LoadPluginDescriptor(file, declared));
    declared.modules.push_back({"Notes", ModuleType::Runtime, LoadingPhase::Default});
    CHECK(SavePluginDescriptor(file, declared));
    options.output_dir = parent / "PaksWithModule";
    const cook::CookReport with_module = cook::Cook(options);
    CHECK(with_module.ok && Has(with_module.modules, "Notes"));
    player::GamePackage package2;
    CHECK(package2.Mount(with_module.pak_file.string()) && package2.LoadManifest(&error));
    not_built.clear();
    const int sink2 = Logger::Instance().AddSink([&](const LogLine& line) {
        if (line.message.find("isn't built into this player") != std::string::npos) not_built.push_back(line.message);
    });
    {
        player::Game game2(package2);
        CHECK(game2.LoadStartupScene(&error));
    }
    Logger::Instance().RemoveSink(sink2);
    // (Physics is not built into every test configuration, so it may be named too: look for ours.)
    CHECK(std::count_if(not_built.begin(), not_built.end(), [](const std::string& line) { return line.find("'Notes'") != std::string::npos; }) == 1);
}

AETHER_TEST(Plugin_AbiMustMatchTheEngine) {
    const stdfs::path dir = Dir("Abi");
    PluginDescriptor current = Desc("Current");
    current.abi = kPluginAbi;
    PluginDescriptor legacy = Desc("Legacy"); // abi 0: written before the field existed
    PluginDescriptor future = Desc("Future");
    future.abi = kPluginAbi + 1;
    Install(dir, current);
    Install(dir, legacy);
    Install(dir, future);

    std::string error;
    PluginDescriptor back;
    CHECK(LoadPluginDescriptor(dir / "Future/Future.aplugin", back, &error) && back.abi == kPluginAbi + 1);

    PluginManager ok;
    ok.AddSearchPath(dir, PluginSource::Project);
    ok.Discover();
    CHECK(ok.Resolve({"Current", "Legacy"}, &error));

    PluginManager bad;
    bad.AddSearchPath(dir, PluginSource::Project);
    bad.Discover();
    CHECK(!bad.Resolve({"Future"}, &error) && error.find("plugin ABI") != std::string::npos);

    // A new scaffold carries the current ABI.
    stdfs::path file;
    CHECK(CreatePluginScaffold(dir, "Fresh", &file, &error));
    CHECK(LoadPluginDescriptor(file, back, &error) && back.abi == kPluginAbi);
}

AETHER_TEST(Plugin_DescriptorLoaderRefusesMalformedInputWithoutThrowing) {
    const auto load = [](const std::string& text, std::string& error) {
        PluginDescriptor d;
        return LoadPluginDescriptorFromMemory(std::span<const u8>(reinterpret_cast<const u8*>(text.data()), text.size()), "test.aplugin", d, &error);
    };
    std::string error;
    CHECK(load(R"({"$type":"Plugin","name":"Coins","modules":[{"name":"Coins"}]})", error));
    CHECK(!load(R"({"$type":5})", error) && error.find("isn't a plugin descriptor") != std::string::npos); // used to throw
    CHECK(!load(R"({"$type":"Plugin","name":["a"]})", error));
    (void)load(R"({"$type":"Plugin","name":"Coins","modules":"no","abi":"one"})", error); // a wrong-typed field keeps its default; it must not throw
    CHECK(!load(R"({"$type":"Plugin","name":"../escape"})", error) && error.find("valid plugin name") != std::string::npos);
    CHECK(!load(R"({"$type":"Plugin","name":"Coins","modules":[{"name":"a/b"}]})", error) && error.find("valid module name") != std::string::npos);
    CHECK(!load("[]", error));
    CHECK(!load("", error));
    CHECK(!load(std::string(kMaxPluginDescriptorBytes + 1, ' '), error) && error.find("too large") != std::string::npos);
}

AETHER_TEST(Plugin_PackageRoundTripAndInstall) {
    const stdfs::path dir = Dir("Package");
    PluginDescriptor d = Desc("Coins", {{"Physics", "1.2", false}, {"Fancy", "", true}}, {{"Coins", ModuleType::Runtime, LoadingPhase::Default}});
    d.has_content = true;
    d.version = "2.0.0";
    Install(dir / "src", d);
    stdfs::create_directories(dir / "src/Coins/Content/Textures");
    std::ofstream(dir / "src/Coins/Content/Textures/coin.txt") << "shiny";
    std::string error;
    CHECK(PackagePlugin(dir / "src/Coins", dir / "Coins.apkg", &error));

    PluginDescriptor seen;
    CHECK(InspectPluginPackage(dir / "Coins.apkg", seen, &error) && seen.name == "Coins" && seen.version == "2.0.0");

    // Dependencies: Physics 1.2+ is required, Fancy is optional.
    PluginInfo physics;
    physics.descriptor = Desc("Physics");
    physics.descriptor.version = "1.0.0";
    CHECK(UnmetDependencies(seen, {}).size() == 1);
    CHECK(UnmetDependencies(seen, {physics}).size() == 1 && UnmetDependencies(seen, {physics})[0].find("found 1.0.0") != std::string::npos);
    physics.descriptor.version = "1.3.0";
    CHECK(UnmetDependencies(seen, {physics}).empty());

    // Install, refuse a second install, replace.
    CHECK(InstallPluginPackage(dir / "Coins.apkg", dir / "Plugins", false, &error));
    CHECK(stdfs::exists(dir / "Plugins/Coins/Coins.aplugin") && stdfs::exists(dir / "Plugins/Coins/Content/Textures/coin.txt"));
    CHECK(!InstallPluginPackage(dir / "Coins.apkg", dir / "Plugins", false, &error) && error.find("already exists") != std::string::npos);
    CHECK(InstallPluginPackage(dir / "Coins.apkg", dir / "Plugins", true, &error));
    CHECK(!stdfs::exists(dir / "Plugins/.Coins.previous") && !stdfs::exists(dir / "Plugins/.Coins.installing"));

    // The installed folder is discovered like any other.
    PluginManager manager;
    manager.AddSearchPath(dir / "Plugins", PluginSource::Project);
    manager.Discover();
    CHECK(manager.Find("Coins") != nullptr);
}

AETHER_TEST(Plugin_PackageRefusesHostileArchives) {
    const stdfs::path dir = Dir("PackageHostile");
    std::string error;
    PluginDescriptor d = Desc("Good");
    PluginDescriptor out;

    // A descriptor for another name than the folder.
    {
        pak::PakWriter w;
        CHECK(SavePluginDescriptor(dir / "tmp.aplugin", Desc("Other")));
        CHECK(w.AddFile("Good/Good.aplugin", (dir / "tmp.aplugin").string()));
        CHECK(w.Write((dir / "mismatch.apkg").string()));
        CHECK(!InspectPluginPackage(dir / "mismatch.apkg", out, &error) && error.find("folder") != std::string::npos);
    }
    // Two top folders.
    {
        pak::PakWriter w;
        CHECK(SavePluginDescriptor(dir / "g.aplugin", d));
        CHECK(w.AddFile("Good/Good.aplugin", (dir / "g.aplugin").string()));
        CHECK(w.Add("Evil/payload.txt", std::string("x")));
        CHECK(w.Write((dir / "two.apkg").string()));
        CHECK(!InspectPluginPackage(dir / "two.apkg", out, &error));
        CHECK(!InstallPluginPackage(dir / "two.apkg", dir / "Plugins", false, &error));
        CHECK(!stdfs::exists(dir / "Plugins/Good") && !stdfs::exists(dir / "Plugins/Evil"));
    }
    // A traversal path is not even a legal archive path.
    {
        pak::PakWriter w;
        CHECK(!w.Add("Good/../../escape.txt", std::string("x")));
    }
    // A plugin for another ABI.
    {
        PluginDescriptor future = Desc("Future");
        future.abi = kPluginAbi + 1;
        Install(dir / "src", future);
        CHECK(!PackagePlugin(dir / "src/Future", dir / "Future.apkg", &error) && error.find("ABI") != std::string::npos);
    }
    // Not an archive at all.
    std::ofstream(dir / "junk.apkg") << "not a package";
    CHECK(!InspectPluginPackage(dir / "junk.apkg", out, &error));
}
