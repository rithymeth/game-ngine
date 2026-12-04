// aether_player: a cooked game, without the editor (Phase 25 step 4,
// a retired planning doc). It mounts the game's .apak archives,
// loads the startup scene and runs it on the fixed-timestep frame loop, in
// a window drawn through the RHI (D3D12 on Windows, Vulkan elsewhere), or
// headless.
//
//   aether_player [--pak <file|dir>]... [--scene <path>] [--frames <n>]
//                 [--headless] [--backend d3d12|vulkan] [--size <w>x<h>]
//                 [--quality <preset>] [--key <64 hex digits>]
//                 [--press <Key>]... [--report] [--user-dir <dir>]
//
// Encrypted archives (§25.6) open with --key, or AETHER_PAK_KEY in the
// environment, or the key a game's player was built with
// (-DAETHER_GAME_PAK_KEY=<hex>).
//
// The window's title, size and vsync, and the quality preset, come from the
// player's settings file (settings.asettings, §28.6) if it has one, else the
// project's settings (§25.5), unless given here. Saves and settings live in
// the player's folder: --user-dir, else AETHER_USER_DIR, then a platform
// plugin's user_data_dir, then the OS's per-user data folder (Saves/ and
// Config/ inside it). A settings file is
// only written when this run changed something (the old
// Saved/Config/Input.json rebinds are moved into it once).
//
// With no --pak it mounts every .apak in Paks/ beside the executable (then
// in the working directory). The manifest's configuration sets the log
// level: Debug logs everything, Development logs info and a stats line
// every second, Shipping only warnings and errors.

#include "aether/player/bindings_migrate.h"
#include "aether/player/frame_report.h"
#include "aether/player/game.h"
#include "aether/platform/platform_plugin.h"
#include "aether/player/scene_renderer.h"
#include "../src/camera_path.h"

#if AETHER_PLAYER_NETCLIENT && AETHER_PLAYER_PHYSICS
#include "aether/server/dedicated_server.h"
#include "aether/net/physics_state.h"
#include "aether/net/interpolation.h"
#include "aether/physics/net_physics_bridge.h"
#endif

#include "aether/core/log.h"
#include "aether/core/version.h"
#include "aether/debug/crash.h"
#include "aether/gameplay/attribute_set.h"
#include "aether/gfx/rhi/device.h"
#if defined(_WIN32)
#include "aether/gfx/rhi/d3d12/d3d12_backend.h"
#endif
#if defined(AETHER_HAS_VULKAN)
#include "aether/gfx/rhi/vulkan/vulkan_backend.h"
#endif
#include "aether/platform/window.h"
#include "aether/pak/pak.h"
#include "aether/reflection/serialize.h"
#include "aether/scene/components.h"
#include "aether/scene/gameplay.h"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <array>
#include <filesystem>
#include <fstream>
#include <memory>
#include <limits>
#include <mutex>
#include <string>
#include <vector>

using namespace aether;
using namespace aether::player;
namespace rhi = aether::gfx::rhi;
namespace stdfs = std::filesystem;

namespace {

constexpr i64 kRecordWarmup = 4;

struct Options {
    std::vector<std::string> paks;
    std::string scene;
    i64 frames = -1;
    bool headless = false;
    bool require_hardware_gpu = false;
    bool offscreen = false; // bounded screenshot proof with no native window
    std::string backend;
    u32 width = 0, height = 0; // 0: the project's
    std::string quality;
    std::string log_file; // optional, never inferred from an argument value
    std::string user_dir; // empty: AETHER_USER_DIR, then the OS's folder
    std::vector<std::string> keys;
    std::vector<std::string> pressed; // keys held for the whole run (headless runs, smoke tests)
    std::string screenshot;
    std::string camera_path;  // --camera-path: a JSON file of camera keyframes the scene's camera follows (src/camera_path.h)
    std::string record_dir;   // --record-dir: write every frame here as frame_00000.bmp, ... (of the camera path, or of --frames frames of a normal run)
    f32 record_fps = 24.0f;   // --record-fps: the film's frame rate when recording without a camera path (a camera path has its own)
    std::string replay_input;          // recorded input for deterministic package verification
    std::string jump_proof;            // replay plus an expected terminal 2D region
    bool jump_trace = false;           // opt-in machine-readable position after each tick
    std::string record_jump_route;      // fixed-tick input capture with a generated landing target
    bool report = false;              // print where the Player-tagged entity ended up
    std::string server; // empty: offline single-player (the default)
    std::string player_name = "player", password, token;
    u32 build_id = 1;
};

// A sink can already be in flight when it is removed. Keep its file alive
// until the last callback returns and serialize writes from worker threads.
class PlayerLogFile {
public:
    bool Open(const std::string& path) {
        output_ = std::make_shared<Output>();
        output_->file.open(stdfs::path(path), std::ios::out | std::ios::trunc);
        if (!output_->file) return false;
        sink_ = Logger::Instance().AddSink([output = output_](const LogLine& line) {
            std::lock_guard<std::mutex> lock(output->mutex);
            output->file << '[' << LogLevelName(line.level) << "] " << line.category << ": " << line.message << '\n';
            output->file.flush();
        });
        return true;
    }

    void WriteResult(const std::string& result) {
        if (!output_) return;
        std::lock_guard<std::mutex> lock(output_->mutex);
        // This is a completed test result, not a diagnostic. Keep it available
        // in Shipping without changing the logger's severity threshold.
        output_->file << "[RESULT] " << result << '\n';
        output_->file.flush();
    }

    ~PlayerLogFile() {
        if (sink_) Logger::Instance().RemoveSink(sink_);
    }

    PlayerLogFile() = default;
    PlayerLogFile(const PlayerLogFile&) = delete;
    PlayerLogFile& operator=(const PlayerLogFile&) = delete;

private:
    struct Output {
        std::mutex mutex;
        std::ofstream file;
    };
    std::shared_ptr<Output> output_;
    int sink_ = 0;
};

void Usage() {
    std::fprintf(stderr,
                 "usage: aether_player [--pak <file|dir>]... [--scene <path>] [--frames <n>] [--headless]\n"
                 "                     [--backend d3d12|vulkan] [--require-hardware-gpu] [--size <w>x<h>] [--quality <preset>]\n"
                 "                     [--key <64 hex digits>] [--press <Key>]... [--screenshot <file.bmp>]\n"
                 "                     [--camera-path <file.json>] [--record-dir <dir> [--record-fps <n>]]\n"
                 "                     [--offscreen --frames <n> --screenshot <file.bmp>] (Vulkan)\n"
                 "                     [--report] [--user-dir <dir>] [--log-file <file>] [--replay-input <file.json>]\n"
                 "                     [--jump-proof <route.json> --user-dir <test folder> [--jump-trace]]\n"
                 "                     [--record-jump-route <new.json> --headless --user-dir <test folder>]\n"
                 "                     [--server <ip:port>] [--name <text>] [--password <text>]\n"
                 "                     [--token <join token>] [--build-id <n>] (opt-in UDP + Jolt)\n");
}

bool ParseArgs(int argc, char** argv, Options& o, const char*& argument_error) {
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        const bool has_value = i + 1 < argc;
        if (a == "--pak" && has_value) {
            o.paks.push_back(argv[++i]);
        } else if (a == "--scene" && has_value) {
            o.scene = argv[++i];
        } else if (a == "--frames") {
            argument_error = "--frames requires a positive integer";
            if (!has_value) return false;
            const char* first = argv[++i];
            const char* last = first + std::strlen(first);
            const auto parsed = std::from_chars(first, last, o.frames);
            if (parsed.ec != std::errc{} || parsed.ptr != last || o.frames <= 0) return false;
            argument_error = "Invalid launch arguments";
        } else if (a == "--headless") {
            o.headless = true;
        } else if (a == "--require-hardware-gpu") {
            o.require_hardware_gpu = true;
        } else if (a == "--offscreen") {
            o.offscreen = true;
        } else if (a == "--press" && has_value) {
            o.pressed.push_back(argv[++i]);
        } else if (a == "--screenshot" && has_value) {
            o.screenshot = argv[++i];
        } else if (a == "--camera-path" && has_value) {
            o.camera_path = argv[++i];
        } else if (a == "--record-dir" && has_value) {
            o.record_dir = argv[++i];
        } else if (a == "--record-fps" && has_value) {
            o.record_fps = std::clamp(static_cast<f32>(std::atof(argv[++i])), 1.0f, 240.0f);
        } else if (a == "--report") {
            o.report = true;
        } else if (a == "--record-jump-route" && has_value) {
            o.record_jump_route = argv[++i];
            if (o.record_jump_route.empty()) return false;
        } else if (a == "--jump-trace") {
            o.jump_trace = true;
        } else if (a == "--jump-proof" && has_value) {
            o.jump_proof = argv[++i];
            if (o.jump_proof.empty()) return false;
        } else if (a == "--replay-input" && has_value) {
            o.replay_input = argv[++i];
        } else if (a == "--key" && has_value) {
            o.keys.push_back(argv[++i]);
        } else if (a == "--log-file" && has_value) {
            o.log_file = argv[++i];
            if (o.log_file.empty()) return false;
        } else if (a == "--user-dir" && has_value) {
            o.user_dir = argv[++i];
        } else if (a == "--quality" && has_value) {
            o.quality = argv[++i];
        } else if (a == "--server" && has_value) {
            o.server = argv[++i];
        } else if (a == "--name" && has_value) {
            o.player_name = argv[++i];
        } else if (a == "--password" && has_value) {
            o.password = argv[++i];
        } else if (a == "--token" && has_value) {
            o.token = argv[++i];
        } else if (a == "--build-id" && has_value) {
            char* end = nullptr;
            const unsigned long long id = std::strtoull(argv[++i], &end, 10);
            if (!*argv[i] || *end != '\0' || id > std::numeric_limits<u32>::max()) return false;
            o.build_id = static_cast<u32>(id);
        } else if (a == "--backend" && has_value) {
            o.backend = argv[++i];
        } else if (a == "--size" && has_value) {
            unsigned w = 0, h = 0;
            if (std::sscanf(argv[++i], "%ux%u", &w, &h) != 2 || w < 64 || h < 64) return false;
            o.width = w, o.height = h;
        } else {
            return false;
        }
    }
    return true;
}

// Read the adapter owned by the actual player device, not a preferred or
// enumerated adapter. The formal RHI interface stays unchanged.
reflect::Json DescribeGpuAdapter(rhi::IDevice& device) {
    const auto backend = device.GetBackend();
    reflect::Json info = {{"backend", backend == rhi::Backend::D3D12 ? "d3d12" : "vulkan"},
                          {"kind", "unknown"}};
#if defined(_WIN32)
    if (backend == rhi::Backend::D3D12) {
        auto& native = static_cast<rhi::d3d12_backend::D3D12Device&>(device).Native();
        Microsoft::WRL::ComPtr<IDXGIAdapter1> adapter;
        const auto luid = native.Handle()->GetAdapterLuid();
        DXGI_ADAPTER_DESC1 desc{};
        if (SUCCEEDED(native.Factory()->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter))) &&
            SUCCEEDED(adapter->GetDesc1(&desc))) {
            info["kind"] = (desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ? "software"
                         : (desc.Flags & DXGI_ADAPTER_FLAG_REMOTE) ? "remote"
                         : desc.VendorId != 0 && desc.DeviceId != 0 ? "hardware" : "unknown";
            char name[sizeof(desc.Description) * 2]{};
            if (WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name,
                                    static_cast<int>(sizeof(name)), nullptr, nullptr) > 0) {
                info["name"] = name;
            }
            info["vendor_id"] = desc.VendorId;
            info["device_id"] = desc.DeviceId;
        }
    }
#endif
#if defined(AETHER_HAS_VULKAN)
    if (backend == rhi::Backend::Vulkan) {
        const auto& native = static_cast<const rhi::vulkan_backend::VulkanDevice&>(device);
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(native.PhysicalDevice(), &props);
        switch (props.deviceType) {
        case VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU:
        case VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU: info["kind"] = "hardware"; break;
        case VK_PHYSICAL_DEVICE_TYPE_CPU: info["kind"] = "software"; break;
        case VK_PHYSICAL_DEVICE_TYPE_VIRTUAL_GPU: info["kind"] = "virtual"; break;
        default: break;
        }
        info["name"] = props.deviceName;
        info["vendor_id"] = props.vendorID;
        info["device_id"] = props.deviceID;
        info["driver_version_raw"] = props.driverVersion;
    }
#endif
    return info;
}

void PrintGpuAdapter(reflect::Json info, u64 submitted_frames) {
    info["submitted_frames"] = submitted_frames;
    // In Shipping the logger intentionally suppresses Info; the receipt is
    // an explicit stdout report just like the simulation frame count.
    std::printf("GPU adapter: %s\n", info.dump(-1, ' ', false, reflect::Json::error_handler_t::replace).c_str());
}

void WriteU16(std::ostream& stream, u16 value) {
    const char bytes[2] = {static_cast<char>(value & 0xff), static_cast<char>((value >> 8) & 0xff)};
    stream.write(bytes, sizeof(bytes));
}

void WriteU32(std::ostream& stream, u32 value) {
    const char bytes[4] = {static_cast<char>(value & 0xff), static_cast<char>((value >> 8) & 0xff),
                           static_cast<char>((value >> 16) & 0xff), static_cast<char>((value >> 24) & 0xff)};
    stream.write(bytes, sizeof(bytes));
}

bool SaveScreenshotBmp(const std::string& path, u32 width, u32 height, const std::vector<u8>& rgba) {
    if (width == 0 || height == 0 || rgba.size() != static_cast<usize>(width) * height * 4) return false;
    std::ofstream file(path, std::ios::binary);
    if (!file) return false;
    const u32 bytes = width * height * 4;
    file.put('B');
    file.put('M');
    WriteU32(file, 54 + bytes);
    WriteU16(file, 0);
    WriteU16(file, 0);
    WriteU32(file, 54);
    WriteU32(file, 40);
    WriteU32(file, width);
    WriteU32(file, static_cast<u32>(-static_cast<i32>(height)));
    WriteU16(file, 1);
    WriteU16(file, 32);
    WriteU32(file, 0);
    WriteU32(file, bytes);
    WriteU32(file, 2835);
    WriteU32(file, 2835);
    WriteU32(file, 0);
    WriteU32(file, 0);
    for (usize i = 0; i < rgba.size(); i += 4) {
        const char bgra[4] = {static_cast<char>(rgba[i + 2]), static_cast<char>(rgba[i + 1]),
                              static_cast<char>(rgba[i]), static_cast<char>(rgba[i + 3])};
        file.write(bgra, sizeof(bgra));
    }
    return file.good();
}

// --pak arguments (a folder means every .apak in it), else Paks/ beside the
// executable (on macOS also ../Resources/Paks, the app bundle layout), else
// Paks/ in the working directory.
std::vector<std::string> PaksToMount(const Options& o, const char* argv0) {
    std::vector<std::string> paks;
    for (const std::string& p : o.paks) {
        std::error_code ec;
        if (stdfs::is_directory(p, ec)) {
            for (std::string& f : GamePackage::FindPaks(p)) paks.push_back(std::move(f));
        } else {
            paks.push_back(p);
        }
    }
    if (!o.paks.empty()) return paks;
    std::error_code ec;
    const stdfs::path exe_dir = stdfs::absolute(argv0, ec).parent_path();
    paks = GamePackage::FindPaks(exe_dir / "Paks");
#ifdef __APPLE__
    // macOS app bundle: <name>.app/Contents/MacOS/<exe> with the paks in Contents/Resources/Paks.
    if (paks.empty()) paks = GamePackage::FindPaks(exe_dir.parent_path() / "Resources" / "Paks");
#endif
    if (paks.empty()) paks = GamePackage::FindPaks("Paks");
    return paks;
}

// Each sample follows the current Player through the same world the packaged game uses.
const Transform* JumpProofPlayer(Game& game) {
    const auto players = FindEntitiesWithTag(game.GetWorld(), "Player");
    const auto* transform = players.size() == 1 ? game.GetWorld().GetComponent<Transform>(players.front()) : nullptr;
    if (!transform || !std::isfinite(transform->position.x) || !std::isfinite(transform->position.y) ||
        !std::isfinite(transform->position.z)) return nullptr;
    return transform;
}

} // namespace

int main(int argc, char** argv) {
    Options options;
    const char* argument_error = "Invalid launch arguments";
    const bool valid_arguments = ParseArgs(argc, argv, options, argument_error);
    PlayerLogFile log;
    if (!options.log_file.empty() && !log.Open(options.log_file)) {
        AETHER_LOG_ERROR("Player", "Couldn't open the requested diagnostic log");
        return 2;
    }
    if (!valid_arguments) {
        AETHER_LOG_ERROR("Player", "%s", argument_error);
        Usage();
        return 2;
    }
    if (!options.record_dir.empty() && options.camera_path.empty() &&
        options.frames > std::numeric_limits<i64>::max() - kRecordWarmup) {
        AETHER_LOG_ERROR("Player", "--frames is too large to include recording warm-up frames");
        return 2;
    }
    if (options.jump_trace && options.jump_proof.empty()) {
        AETHER_LOG_ERROR("Player", "--jump-trace requires --jump-proof");
        return 2;
    }
    if (!options.jump_proof.empty()) {
        if (options.user_dir.empty() || !options.replay_input.empty() || !options.server.empty() ||
            !options.camera_path.empty() || !options.record_dir.empty() || !options.screenshot.empty() || !options.pressed.empty()) {
            AETHER_LOG_ERROR("Player", "Jump Proof requires --user-dir and cannot be combined with other input, network or capture modes");
            return 2;
        }
        options.headless = true;
        options.replay_input = options.jump_proof;
    }
    if (!options.record_jump_route.empty()) {
        std::error_code ec;
        const bool exists = stdfs::exists(options.record_jump_route, ec);
        if (!options.headless || options.user_dir.empty() || !options.jump_proof.empty() ||
            !options.server.empty() || !options.camera_path.empty() || !options.record_dir.empty() ||
            !options.screenshot.empty() || (options.replay_input.empty() && options.frames <= 0)) {
            AETHER_LOG_ERROR("Player", "Route recording requires --headless, --user-dir, and a bounded run; no proof, network or capture modes");
            return 2;
        }
        if (ec || exists) {
            AETHER_LOG_ERROR("Player", "Route recording requires a new output path");
            return 2;
        }
    }
    if (std::getenv("AETHER_PLAYER_HEADLESS")) options.headless = true;
    if (options.require_hardware_gpu && (options.headless || options.offscreen)) {
        AETHER_LOG_ERROR("Player", "--require-hardware-gpu requires a windowed run");
        return 2;
    }
    if (options.require_hardware_gpu && !options.backend.empty() && options.backend != "vulkan"
        && options.backend != "d3d12") {
        AETHER_LOG_ERROR("Player", "--require-hardware-gpu needs a known backend (d3d12 or vulkan)");
        return 2;
    }
#if !defined(_WIN32)
    if (options.require_hardware_gpu && options.backend == "d3d12") {
        AETHER_LOG_ERROR("Player", "--require-hardware-gpu cannot use D3D12 on this platform");
        return 2;
    }
#endif
    if (options.offscreen) {
        if (options.headless || options.frames <= 0 || options.screenshot.empty() ||
            !options.camera_path.empty() || !options.record_dir.empty() || !options.server.empty() ||
            (!options.backend.empty() && options.backend != "vulkan")) {
            AETHER_LOG_ERROR("Player", "--offscreen requires --frames and --screenshot, uses Vulkan, and cannot be combined with headless, recording, camera paths, or networking");
            return 2;
        }
        if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) {
            AETHER_LOG_ERROR("Player", "--offscreen requires a build with Vulkan");
            return 2;
        }
    }

#if !defined(AETHER_HAS_WINDOW) || (!defined(_WIN32) && !defined(AETHER_HAS_VULKAN))
    if (!options.offscreen && (!options.headless || !options.screenshot.empty() || !options.record_dir.empty())) {
        AETHER_LOG_ERROR("Player", "this build only supports --headless runs without screenshots or recording");
        return 2;
    }
#endif

    GamePackage package;
    std::vector<std::string> keys = options.keys;
    if (const char* env = std::getenv("AETHER_PAK_KEY")) keys.push_back(env);
#ifdef AETHER_GAME_PAK_KEY
    keys.push_back(AETHER_GAME_PAK_KEY);
#endif
    for (const std::string& hex : keys) {
        pak::PakKey key;
        if (!pak::PakKey::FromHex(hex, key)) {
            AETHER_LOG_ERROR("Player", "a key must be 64 hex digits");
            return 2;
        }
        package.AddKey(key);
    }
    const std::vector<std::string> paks = PaksToMount(options, argv[0]);
    if (paks.empty()) {
        AETHER_LOG_ERROR("Player", "no .apak to mount (pass --pak, or put them in Paks/)");
        return 1;
    }
    std::string error;
    for (usize i = 0; i < paks.size(); ++i) {
        if (!package.Mount(paks[i], static_cast<int>(i), &error)) {
            AETHER_LOG_ERROR("Player", "%s", error.c_str());
            return 1;
        }
    }
    if (!package.LoadManifest(&error)) {
        AETHER_LOG_ERROR("Player", "%s", error.c_str());
        return 1;
    }
    const GameManifest& manifest = package.Manifest();
    const cook::BuildConfiguration config = manifest.configuration;
    Logger::Instance().SetMinLevel(config == cook::BuildConfiguration::Debug         ? LogLevel::Trace
                                   : config == cook::BuildConfiguration::Development ? LogLevel::Info
                                                                                    : LogLevel::Warn);
    AETHER_LOG_INFO("Player", "%s (%s), %zu archive(s), %zu assets", manifest.project.c_str(),
                    cook::ConfigurationName(config), paks.size(), manifest.assets.size());
    for (const std::string& dlc : package.Dlcs()) AETHER_LOG_INFO("Player", "DLC: %s", dlc.c_str());

    struct PlatformPluginSession {
        PlatformPlugins& plugins;
        explicit PlatformPluginSession(PlatformPlugins& value) : plugins(value) { plugins.Startup(); }
        ~PlatformPluginSession() { plugins.Shutdown(); }
    } platform_session(PlatformPlugins::Get());

    // The player's folder, settings and old rebinds, before the scene: the
    // settings decide the window and quality, the rebinds the input contexts.
    Game game(package);
    game.UsePlatformLifecycle(platform_session.plugins.Lifecycle());
    const UserPaths user_paths = ResolveUserPaths(manifest.project, options.user_dir,
                                                   platform_session.plugins.UserDataDir(""));
    game.SetUserPaths(user_paths);
    CrashConfig crash_config;
    crash_config.directory = (user_paths.root / "Crashes").string();
    crash_config.app_name = manifest.project;
    crash_config.build = kEngineVersion;
    if (!CrashHandler::Install(crash_config, &error))
        AETHER_LOG_WARN("Crash", "Crash reports are unavailable: %s", error.c_str());
    else {
        CrashHandler::SetContext("project", manifest.project);
        CrashHandler::SetContext("configuration", cook::ConfigurationName(config));
        CrashHandler::SetContext("scene", options.scene.empty() ? "startup" : std::filesystem::path(options.scene).filename().string());
    }
    // The window can't change after it opens, so the settings' window values
    // are only recorded here, then used when it is created below.
    struct Chosen {
        u32 width = 0, height = 0;
        bool fullscreen = false, vsync = true;
    } chosen;
    SettingsTargets targets;
    targets.set_window = [&](u32 w, u32 h, bool fullscreen, bool vsync) { chosen = {w, h, fullscreen, vsync}; };
    // A quality change made while playing (the settings menu) is picked up by the frame loop; the one the loading below reports is not.
    std::string live_quality;
    bool quality_changed = false;
    targets.set_quality = [&](const std::string& name) { live_quality = name, quality_changed = true; };
    for (const std::string& w : game.LoadSettings(targets)) AETHER_LOG_WARN("Player", "%s", w.c_str());
    quality_changed = false;
    // A settings file counts only if there is one: the defaults (1280x720,
    // High) must not override the project's own.
    std::error_code settings_ec;
    const bool have_settings = stdfs::exists(game.Settings().Path(), settings_ec);
    for (const std::string& w : MigrateLegacyBindings(user_paths.root, game.Settings())) AETHER_LOG_WARN("Player", "%s", w.c_str());
    const std::string initial_settings_json = reflect::ToJson(game.Settings().Get()).dump();
    const auto settings_changed = [&] { return reflect::ToJson(game.Settings().Get()).dump() != initial_settings_json; };

    const std::string wanted_quality = !options.quality.empty() ? options.quality : (have_settings ? game.Settings().Get().quality : std::string());
    const QualityPreset* quality = ChooseQuality(manifest, wanted_quality);
    if (!wanted_quality.empty() && (!quality || quality->name != wanted_quality)) {
        AETHER_LOG_WARN("Player", "No quality preset '%s'", wanted_quality.c_str());
    }
    if (quality) {
        AETHER_LOG_INFO("Player", "Quality: %s (resolution x%.2f, %u shadow cascades at %u, MSAA x%u)", quality->name.c_str(),
                        quality->resolution_scale, quality->shadow_cascades, quality->shadow_resolution,
                        quality->msaa_samples);
    }
    const bool vsync = have_settings ? chosen.vsync : manifest.vsync;
    f32 render_scale = quality ? quality->resolution_scale : 1.0f;
    if (have_settings && chosen.fullscreen) AETHER_LOG_WARN("Player", "Fullscreen is saved in the settings but isn't supported by this window yet");

    const bool loaded = options.scene.empty() ? game.LoadStartupScene(&error) : game.LoadScene(options.scene, &error);
    if (!loaded) {
        AETHER_LOG_ERROR("Player", "%s", error.c_str());
        return 1;
    }

    const std::string proof_scene = pak::NormalizePath(game.SceneName());

    // Keep the UDP client alive for the whole game session. It shares the
    // loaded Game World, which also owns the PhysicsScene's ECS entities.
#if AETHER_PLAYER_NETCLIENT && AETHER_PLAYER_PHYSICS
    std::unique_ptr<server::NetClient> network_client;
    std::unique_ptr<net::SnapshotInterpolation> render_interpolation;
    std::chrono::steady_clock::time_point network_start;
    if (!options.server.empty()) {
        if (!options.replay_input.empty()) {
            AETHER_LOG_ERROR("Player", "--server cannot be combined with --replay-input");
            return 2;
        }
        const auto address = net::Address::Parse(options.server);
        if (!address) {
            AETHER_LOG_ERROR("Player", "--server must be an IPv4 address and port");
            return 2;
        }
        if (!game.PhysicsQueries()) {
            AETHER_LOG_ERROR("Player", "no PhysicsScene available for multiplayer");
            return 1;
        }
        server::NetClientConfig cfg;
        cfg.server = *address;
        cfg.name = options.player_name;
        cfg.password = options.password;
        cfg.token = options.token;
        if (cfg.password.empty()) {
            if (const char* value = std::getenv("AETHER_SERVER_PASSWORD")) cfg.password = value;
        }
        if (cfg.token.empty()) {
            if (const char* value = std::getenv("AETHER_JOIN_TOKEN")) cfg.token = value;
        }
        cfg.build_id = options.build_id;
        cfg.send_rpc = false; // no headless smoke-test Ping in the shipped game
        cfg.duration = std::numeric_limits<f64>::max();
        network_client = std::make_unique<server::NetClient>();
        if (!network_client->UseWorld(game.GetWorld())) return 1;
        network_client->OnSnapshotApplied([&game](World& world) {
            // Only accepted snapshots enter here. Physics and Net remain
            // independent; the shipped host owns this integration.
            if (&world != &game.GetWorld()) return;
            if (PhysicsScene* scene = game.PhysicsQueries())
                ApplyAuthoritativePhysicsSnapshot<net::NetPhysicsState>(world, *scene);
        });
        network_start = std::chrono::steady_clock::now();
        if (!network_client->Start(cfg, 0.0, &error)) {
            AETHER_LOG_ERROR("Player", "UDP join failed: %s", error.c_str());
            return 1;
        }
        game.SetAuthoritativePhysicsClient(true); // no local Jolt/character stepping
        // Existing Net interpolation buffers render poses separately from the
        // authoritative Game World shared with Jolt and the UDP client.
        render_interpolation = std::make_unique<net::SnapshotInterpolation>(
            game.GetWorld(), *network_client->Replication());
        render_interpolation->SetRenderOnly(true);
    }
#else
    if (!options.server.empty()) {
        AETHER_LOG_ERROR("Player", "UDP physics client requires ServerCore and Jolt");
        return 2;
    }
#endif

    try {
        struct ReplayEvent { i64 frame; input::Key key; f32 value; };
        struct JumpTarget { f64 min_x, max_x, min_y, max_y; };
        JumpTarget target{};
        reflect::Json jump_result;
        reflect::Json recorded_events = reflect::Json::array(), recorded_route;
        std::array<f32, input::kKeyCount> recorded_values{};
        std::vector<ReplayEvent> replay;
        if (!options.replay_input.empty()) {
            std::ifstream stream(options.replay_input);
            const auto json = reflect::Json::parse(stream, nullptr, false);
            if (!options.jump_proof.empty()) {
                if (json.contains("scene") || json.contains("fixed_hz")) {
                    const auto scene = json.find("scene"), hz = json.find("fixed_hz");
                    if (scene == json.end() || !scene->is_string() || hz == json.end() || !hz->is_number()) {
                        AETHER_LOG_ERROR("Player", "Jump Proof route binding needs both scene and fixed_hz");
                        return 2;
                    }
                    const std::string expected_scene = pak::NormalizePath(scene->get_ref<const std::string&>());
                    const f32 expected_hz = hz->get<f32>();
                    if (expected_scene.empty() || !std::isfinite(expected_hz) || expected_hz <= 0.0f) {
                        AETHER_LOG_ERROR("Player", "Jump Proof route binding needs a valid scene and positive finite fixed_hz");
                        return 2;
                    }
                    if (expected_scene != proof_scene) {
                        AETHER_LOG_ERROR("Player", "Jump Proof scene mismatch: recorded '%s', package loaded '%s'",
                                         expected_scene.c_str(), proof_scene.c_str());
                        return 2;
                    }
                    if (expected_hz != manifest.fixed_timestep_hz) {
                        AETHER_LOG_ERROR("Player", "Jump Proof fixed tick rate mismatch: recorded %.9g Hz, package uses %.9g Hz",
                                         expected_hz, manifest.fixed_timestep_hz);
                        return 2;
                    }
                }
                const auto bounds = json.is_object() ? json.find("target") : json.end();
                const auto number = [&](const char* key, f64& value) {
                    if (bounds == json.end() || !bounds->is_object()) return false;
                    const auto it = bounds->find(key);
                    if (it == bounds->end() || !it->is_number()) return false;
                    value = it->get<f64>();
                    return std::isfinite(value);
                };
                if (!number("min_x", target.min_x) || !number("max_x", target.max_x) ||
                    !number("min_y", target.min_y) || !number("max_y", target.max_y) ||
                    target.min_x > target.max_x || target.min_y > target.max_y) {
                    AETHER_LOG_ERROR("Player", "Jump Proof needs finite and ordered target bounds: min_x, max_x, min_y, max_y");
                    return 2;
                }
            } else if (json.is_discarded()) {
                throw std::runtime_error("Invalid replay JSON");
            }
            const i64 frames = json.at("frames").get<i64>();
            if (frames <= 0 || frames > 360000) throw std::runtime_error("Invalid replay frame count");
            if (options.frames >= 0 && options.frames != frames) throw std::runtime_error("Replay frame count differs from --frames");
            options.frames = frames;
            i64 previous = 0;
            for (const auto& event : json.at("events")) {
                const i64 frame = event.at("frame").get<i64>();
                const auto key = input::KeyFromName(event.at("key").get<std::string>());
                const f32 value = event.at("value").get<f32>();
                if (frame < previous || frame >= frames || key == input::Key::None || !std::isfinite(value))
                    throw std::runtime_error("Invalid replay input event");
                replay.push_back({frame, key, value});
                previous = frame;
            }
        }
        if (options.jump_trace) {
            auto events = reflect::Json::array();
            for (const auto& event : replay)
                events.push_back({{"frame", event.frame}, {"key", input::KeyName(event.key)}, {"value", event.value}});
            const reflect::Json route = {{"frames", options.frames}, {"fixed_hz", manifest.fixed_timestep_hz},
                {"scene", proof_scene},
                {"target", {{"min_x", target.min_x}, {"max_x", target.max_x}, {"min_y", target.min_y}, {"max_y", target.max_y}}},
                {"events", std::move(events)}};
            std::printf("Jump Route: %s\n", route.dump().c_str());
        }
        if (!options.record_jump_route.empty() && (options.frames <= 0 || options.frames > 20000)) {
            AETHER_LOG_ERROR("Player", "Route recording supports 1 to 20000 simulation frames");
            return 2;
        }
        usize replay_cursor = 0;
        input::InputState replay_held;
        std::unique_ptr<Window> window;
        std::unique_ptr<rhi::IDevice> device;
        std::unique_ptr<rhi::ISwapChain> swap_chain;
        std::vector<std::unique_ptr<rhi::ICommandList>> command_lists;
        std::vector<u64> frame_fences;
        std::unique_ptr<SceneRenderer> scene_renderer;
        reflect::Json gpu_adapter = {{"backend", "none"}, {"kind", "none"}};
        u64 submitted_gpu_frames = 0;
        bool resized = false;
        bool can_stretch = false; // whether the swap chain may be smaller than the window (D3D12)
        const u32 requested_width = options.width ? options.width : (have_settings ? chosen.width : manifest.window_width);
        const u32 requested_height = options.height ? options.height : (have_settings ? chosen.height : manifest.window_height);
        if (!options.headless && !options.offscreen) {
            WindowDesc desc;
            desc.title = !manifest.window_title.empty() ? manifest.window_title
                         : manifest.project.empty()    ? "Aether"
                                                       : manifest.project;
            if (config != cook::BuildConfiguration::Shipping) {
                desc.title += std::string(" (") + cook::ConfigurationName(config) + ")";
            }
            desc.width = requested_width;
            desc.height = requested_height;
            window = std::make_unique<Window>(desc);
            if (!window->IsValid()) {
                AETHER_LOG_WARN("Player", "No window could be opened; running headless");
                window.reset();
            }
        }
        if (window || options.offscreen) {
#if defined(_WIN32)
            rhi::Backend backend = options.offscreen || options.backend == "vulkan" ? rhi::Backend::Vulkan : rhi::Backend::D3D12;
            void* native = window ? window->NativeHandle() : nullptr;
#else
            rhi::Backend backend = rhi::Backend::Vulkan;
            void* native = window ? window->PlatformWindow() : nullptr;
#endif
            // Ray-traced sun shadows need the Vulkan ray tracing extensions, which are off unless asked for as the device is made.
            if (const char* rt_shadows = std::getenv("AETHER_RENDER_RT_SHADOWS"); rt_shadows != nullptr && std::string(rt_shadows) == "1") {
#if defined(_WIN32)
                _putenv_s("AETHER_VK_RAY_TRACING", "1");
#else
                setenv("AETHER_VK_RAY_TRACING", "1", 1);
#endif
            }
            device = rhi::CreateDevice(backend, config == cook::BuildConfiguration::Debug);
            if (device) {
                if (options.report || options.require_hardware_gpu) gpu_adapter = DescribeGpuAdapter(*device);
                if (options.require_hardware_gpu && gpu_adapter.at("kind") != "hardware") {
                    PrintGpuAdapter(gpu_adapter, 0);
                    AETHER_LOG_ERROR("Player", "--require-hardware-gpu rejected the selected adapter");
                    return 4;
                }
                // A swap chain smaller than the window is stretched to fit by D3D12's flip model; a Vulkan surface has to match the window.
                if (backend != rhi::Backend::D3D12 && render_scale < 1.0f) {
                    AETHER_LOG_WARN("Player", "Resolution scale x%.2f needs a stretched swap chain, which only D3D12 has here; drawing at full size", render_scale);
                    render_scale = 1.0f;
                }
                can_stretch = backend == rhi::Backend::D3D12;
                const RenderSize first = ScaledRenderSize(window ? window->Width() : requested_width,
                                                          window ? window->Height() : requested_height, render_scale);
                swap_chain = device->CreateSwapChain(native, first.width, first.height, 2);
                const u32 frame_count = std::max(swap_chain->BufferCount(), 1u);
                command_lists.reserve(frame_count);
                frame_fences.assign(frame_count, 0);
                for (u32 frame = 0; frame < frame_count; ++frame) {
                    command_lists.push_back(device->CreateCommandList());
                }
                scene_renderer = std::make_unique<SceneRenderer>(*device, *swap_chain, package);
#if AETHER_PLAYER_NETCLIENT && AETHER_PLAYER_PHYSICS
                if (render_interpolation) {
                    scene_renderer->SetRenderPoseSampler([&](Entity entity, Transform& visual) {
                        const auto* identity = game.GetWorld().GetComponent<net::NetIdentity>(entity);
                        return identity && !identity->locally_owned &&
                               render_interpolation->SampleRenderTransform(identity->net_id, visual);
                    });
                }
#endif
                if (quality) {
                    scene_renderer->SetViewDistance(quality->view_distance);
                    scene_renderer->SetBloom(quality->bloom);
                    scene_renderer->SetShadows(quality->shadow_resolution, quality->shadow_cascades);
                }
                if (window) window->on_resize = [&](u32, u32) { resized = true; };
                if (options.offscreen) AETHER_LOG_INFO("Player", "Rendering offscreen with Vulkan");
            } else if (options.offscreen) {
                AETHER_LOG_ERROR("Player", "Could not create a Vulkan device for --offscreen");
                return 4;
            } else {
                AETHER_LOG_WARN("Player", "No graphics device; running without drawing");
            }
        }

        if (options.require_hardware_gpu && !swap_chain) {
            PrintGpuAdapter(gpu_adapter, 0);
            AETHER_LOG_ERROR("Player", "--require-hardware-gpu could not open a rendering window");
            return 4;
        }

        // --press holds its keys for the whole run. They are set again every frame below: a window that loses the keyboard
        // (always, under a virtual display; on a desktop, when another window is clicked) clears every held key, and setting
        // them once here left a windowed smoke run with no input after its first focus event.
        std::vector<input::Key> held_keys;
        for (const std::string& name : options.pressed) {
            const input::Key key = input::KeyFromName(name);
            if (key == input::Key::None) {
                AETHER_LOG_ERROR("Player", "no key named '%s'", name.c_str());
                return 2;
            }
            held_keys.push_back(key);
            game.Input().SetButton(key, true);
        }
        if (window && !game.StartAudioOutput(&error)) AETHER_LOG_WARN("Player", "Audio output: %s", error.c_str());
        game.BeginPlay();
        // A camera path: the scene's camera follows it, game time advances one film frame a frame, and with --record-dir every frame is written. A few
        // frames at the first pose come first (not recorded) so resources are in and the temporal filter has settled.
        CameraPath camera_path;
        if (!options.camera_path.empty()) {
            std::ifstream file(options.camera_path);
            const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
            std::string path_error;
            if (!file || !ParseCameraPath(text, camera_path, &path_error)) {
                AETHER_LOG_ERROR("Player", "%s: %s", options.camera_path.c_str(), file ? path_error.c_str() : "cannot read it");
                return 2;
            }
            if (options.frames < 0) options.frames = kRecordWarmup + camera_path.FrameCount();
            if (!options.record_dir.empty()) std::filesystem::create_directories(options.record_dir);
            AETHER_LOG_INFO("Player", "Camera path: %.2f s at %.0f fps, %u frames%s", camera_path.Duration(), camera_path.fps, camera_path.FrameCount(),
                            options.record_dir.empty() ? "" : ", recording");
        }
        // Recording without a camera path films a normal run: the scene's own sequences, animation and physics play at the film's frame rate, a frame of game time
        // each, so a cutscene made with the sequencer comes out frame by frame. --frames says how many frames to write.
        const bool recording = !options.record_dir.empty();
        const f32 film_fps = camera_path.keys.empty() ? options.record_fps : camera_path.fps;
        if (recording && camera_path.keys.empty()) {
            if (options.frames <= 0) {
                AETHER_LOG_ERROR("Player", "--record-dir without a camera path needs --frames <n>, the number of frames to write");
                return 2;
            }
            options.frames += kRecordWarmup;
            std::filesystem::create_directories(options.record_dir);
            AETHER_LOG_INFO("Player", "Recording %lld frames at %.0f fps", static_cast<long long>(options.frames - kRecordWarmup), film_fps);
        }
        u32 frame_slot = 0;
        bool screenshot_written = false;
        bool screenshot_failed = false;
        bool network_failed = false;
        auto last = std::chrono::steady_clock::now();
        auto last_stats = last;
        FrameReport frame_report;
        SceneRenderer::GpuTimings last_gpu;
        for (i64 frame = 0; options.frames < 0 || frame < options.frames; ++frame) {
            if (window) {
                if (!window->PumpMessages()) break;
                ApplyWindowEvents(window->TakeEvents(), game.Input());
                for (const input::Key key : held_keys) game.Input().SetButton(key, true);
                if (window->IsMinimized()) continue;
            }
            const auto now = std::chrono::steady_clock::now();
            // Headless runs step at the fixed rate, so a run is reproducible.
            const f32 dt = window && options.replay_input.empty() ? (std::min)(std::chrono::duration<f32>(now - last).count(), 0.25f)
                                  : 1.0f / manifest.fixed_timestep_hz;
            last = now;
            if (!options.screenshot.empty()) {
                // Ignore incidental cursor motion during a proof capture so
                // its camera stays at the startup scene's deterministic pose.
                game.Input().EndFrame();
            }
            if (!options.replay_input.empty()) {
                // The trace owns raw input; incidental window input cannot alter verification.
                replay_held.EndFrame();
                while (replay_cursor < replay.size() && replay[replay_cursor].frame == frame) {
                    const auto& event = replay[replay_cursor++];
                    replay_held.SetAxis(event.key, event.value);
                }
                game.Input() = replay_held;
            }
            if (quality_changed) {
                quality_changed = false;
                if (const QualityPreset* next = ChooseQuality(manifest, live_quality); next && next->name == live_quality) {
                    AETHER_LOG_INFO("Player", "Quality: %s (resolution x%.2f, view distance %.0f m)", next->name.c_str(), next->resolution_scale, next->view_distance);
                    render_scale = can_stretch ? next->resolution_scale : 1.0f;
                    if (scene_renderer) {
                        scene_renderer->SetViewDistance(next->view_distance);
                        scene_renderer->SetBloom(next->bloom);
                        scene_renderer->SetShadows(next->shadow_resolution, next->shadow_cascades);
                    }
                    resized = window != nullptr; // only a native window has a new size
                } else {
                    AETHER_LOG_WARN("Player", "No quality preset '%s'", live_quality.c_str());
                }
            }
            if (swap_chain && window && window->Width() > 0 && window->Height() > 0) {
                game.SetUiPointerScale(static_cast<f32>(swap_chain->Width()) / static_cast<f32>(window->Width()),
                                       static_cast<f32>(swap_chain->Height()) / static_cast<f32>(window->Height()));
            }
#if AETHER_PLAYER_NETCLIENT && AETHER_PLAYER_PHYSICS
            if (network_client) {
                network_client->Tick(std::chrono::duration<f64>(now - network_start).count());
                if (network_client->Done()) {
                    AETHER_LOG_ERROR("Player", "UDP session ended: %s", network_client->Result().join_result.c_str());
                    network_failed = true;
                    break;
                }
            }
#endif
            f32 tick_dt = dt;
            if (!camera_path.keys.empty()) {
                const i64 film_frame = std::max<i64>(frame - kRecordWarmup, 0);
                const f32 film_time = static_cast<f32>(film_frame) / camera_path.fps;
                const CameraKey pose = SampleCameraPath(camera_path, film_time);
                bool placed = false;
                game.GetWorld().ForEach<Transform, Camera>([&](Transform& transform, Camera& camera) {
                    if (placed) return;
                    placed = true;
                    transform.position = pose.position;
                    transform.rotation = CameraPoseRotation(pose);
                    if (pose.fov_degrees > 0.0f) camera.fov_degrees = pose.fov_degrees;
                });
            }
            if (recording || !camera_path.keys.empty()) tick_dt = frame < kRecordWarmup ? 0.0f : 1.0f / film_fps; // the film's clock: water, wind and sequences move 1 / fps a frame
            if (!options.record_jump_route.empty()) {
                for (usize i = 1; i < input::kKeyCount; ++i) {
                    const auto key = static_cast<input::Key>(i);
                    const f32 value = game.Input().Value(key);
                    if (value == recorded_values[i]) continue;
                    if (!std::isfinite(value) || recorded_events.size() >= 100000) {
                        AETHER_LOG_ERROR("Player", "Route recording exceeded the input limit or saw a non-finite input");
                        return 2;
                    }
                    recorded_events.push_back({{"frame", frame}, {"key", input::KeyName(key)}, {"value", value}});
                    if (!input::IsDelta(key)) recorded_values[i] = value; // replay resets deltas every tick
                }
            }
            game.Tick(tick_dt);
            if (options.jump_trace) {
                reflect::Json position;
                if (const auto* player = JumpProofPlayer(game)) {
                    const auto& p = player->position;
                    position = {p.x, p.y, p.z};
                }
                std::printf("Jump Trace: %s\n", reflect::Json({{"frame", frame + 1}, {"position", position}}).dump().c_str());
            }
            if (game.ExitRequested()) break;
#if AETHER_PLAYER_NETCLIENT && AETHER_PLAYER_PHYSICS
            if (render_interpolation)
                render_interpolation->Update(std::chrono::duration<f64>(now - network_start).count());
#endif

            if (swap_chain) {
                device->WaitForFence(frame_fences[frame_slot]);
                if (resized) {
                    for (u64 pending_fence : frame_fences) device->WaitForFence(pending_fence);
                    const RenderSize size = ScaledRenderSize(window->Width(), window->Height(), render_scale);
                    swap_chain->Resize(size.width, size.height);
                    resized = false;
                }
                swap_chain->AcquireNextImage();
                rhi::ICommandList& cmd = *command_lists[frame_slot];
                cmd.Reset();
                if (scene_renderer) {
                    scene_renderer->Draw(game, cmd, frame_slot);
                    // AETHER_PLAYER_GPU_TIMING=1: the GPU's time by stage for the newest finished frame, one line a frame (a few frames behind the one just drawn).
                    static const bool log_gpu_timing = std::getenv("AETHER_PLAYER_GPU_TIMING") != nullptr;
                    if (log_gpu_timing) {
                        const SceneRenderer::GpuTimings t = scene_renderer->GpuFrameTimings();
                        if (t.valid) AETHER_LOG_INFO("Player", "GpuTiming frame %.2f ms: shadows %.2f, scene %.2f, post %.2f", t.frame_ms, t.shadows_ms, t.scene_ms, t.post_ms);
                    }
                    // AETHER_PLAYER_VIRTUAL_GEOMETRY_STATS=1 (with AETHER_VIRTUAL_GEOMETRY=1): what the cluster path chose, twice a second at 60 frames a second.
                    static const bool log_virtual_geometry = std::getenv("AETHER_PLAYER_VIRTUAL_GEOMETRY_STATS") != nullptr;
                    if (log_virtual_geometry && frame % 30 == 0) {
                        const SceneRenderer::VirtualGeometryStats v = scene_renderer->VirtualGeometry();
                        if (v.enabled) AETHER_LOG_INFO("Player", "VirtualGeometry: %u primitive(s) with clusters, %u draw(s) this frame sending %llu of %llu triangles", v.primitives, v.draws,
                                                       static_cast<unsigned long long>(v.triangles_drawn), static_cast<unsigned long long>(v.triangles_full));
                    }
                    if (options.report) {
                        // One sample per finished frame: the newest timing is repeated until the next frame finishes, so only a changed one counts.
                        const SceneRenderer::GpuTimings t = scene_renderer->GpuFrameTimings();
                        if (t.valid && (t.frame_ms != last_gpu.frame_ms || t.scene_ms != last_gpu.scene_ms || t.shadows_ms != last_gpu.shadows_ms || t.post_ms != last_gpu.post_ms)) {
                            frame_report.AddGpu(t.frame_ms, t.shadows_ms, t.scene_ms, t.post_ms);
                            last_gpu = t;
                        }
                    }
                } else {
                    cmd.BeginRenderPass(*swap_chain, {0.015f, 0.025f, 0.045f, 1.0f});
                    cmd.EndRenderPass();
                }
                cmd.Close();
                frame_fences[frame_slot] = device->Submit(cmd, swap_chain.get());
                const bool should_capture = options.frames < 0 || frame + 1 >= options.frames;
                if (!options.screenshot.empty() && !screenshot_written && should_capture) {
                    std::vector<u8> rgba;
                    screenshot_written = true;
                    if (swap_chain->ReadBack(rgba) &&
                        SaveScreenshotBmp(options.screenshot, swap_chain->Width(), swap_chain->Height(), rgba)) {
                        AETHER_LOG_INFO("Player", "Saved rendered frame to %s", options.screenshot.c_str());
                    } else {
                        AETHER_LOG_ERROR("Player", "Couldn't read back or save rendered frame to %s", options.screenshot.c_str());
                        screenshot_failed = true;
                    }
                }
                if (recording && frame >= kRecordWarmup) {
                    std::vector<u8> rgba;
                    char name[32];
                    std::snprintf(name, sizeof(name), "frame_%05lld.bmp", static_cast<long long>(frame - kRecordWarmup));
                    if (!swap_chain->ReadBack(rgba) || !SaveScreenshotBmp((std::filesystem::path(options.record_dir) / name).string(), swap_chain->Width(), swap_chain->Height(), rgba)) {
                        AETHER_LOG_ERROR("Player", "Couldn't record frame %s", name);
                        screenshot_failed = true;
                    }
                }
                swap_chain->Present(window && vsync);
                ++submitted_gpu_frames;
                frame_slot = (frame_slot + 1) % static_cast<u32>(frame_fences.size());
            }
            if (options.report) frame_report.AddFrame(std::chrono::duration<f32, std::milli>(std::chrono::steady_clock::now() - now).count());
            if (config != cook::BuildConfiguration::Shipping && now - last_stats >= std::chrono::seconds(1)) {
                last_stats = now;
                const GameStats s = game.Stats();
                AETHER_LOG_INFO("Player", "frame %llu, %.1f s, %llu fixed steps, %zu entities, %zu bodies, %zu scripts, %zu Blueprints",
                                static_cast<unsigned long long>(s.frames), s.time,
                                static_cast<unsigned long long>(s.fixed_steps), s.entities, s.physics_bodies,
                                s.script_instances, s.blueprint_instances);
            }
        }
        if (device) {
            for (u64 pending_fence : frame_fences) device->WaitForFence(pending_fence);
        }
        if (options.report || options.require_hardware_gpu) PrintGpuAdapter(gpu_adapter, submitted_gpu_frames);
        if (options.require_hardware_gpu && submitted_gpu_frames == 0) {
            AETHER_LOG_ERROR("Player", "--require-hardware-gpu completed without submitting a frame");
            return 4;
        }
        if (options.report) {
            // Shipping suppresses the info log and frame timings omit warm-up samples.
            // Report the completed simulation count independently of both.
            const std::string frames = "Simulation frames: " + std::to_string(game.Stats().frames);
            log.WriteResult(frames);
            std::printf("%s\n", frames.c_str());
            std::fputs(frame_report.Text().c_str(), stdout);
            for (const Entity e : FindEntitiesWithTag(game.GetWorld(), "Player")) {
                if (const Transform* t = game.GetWorld().GetComponent<Transform>(e)) {
                    std::printf("Player at (%.3f, %.3f, %.3f)\n", t->position.x, t->position.y, t->position.z);
                }
                if (const auto* attributes = game.GetWorld().GetComponent<gas::AttributeSet>(e)) {
                    std::printf("Player attributes: %s\n", reflect::Json({{"Health", attributes->Get("Health")},
                        {"MissionStage", attributes->Get("MissionStage")}, {"ArchiveTime", attributes->Get("ArchiveTime")},
                        {"ArchiveComplete", attributes->Get("ArchiveComplete")},
                        {"CampaignAct", attributes->Get("CampaignAct")}, {"Ending", attributes->Get("Ending")},
                        {"Energy", attributes->Get("Energy")}, {"AnimationState", attributes->Get("AnimationState")}}).dump().c_str());
                }
            }
        }
        if (!options.jump_proof.empty()) {
            const auto* transform = JumpProofPlayer(game);
            if (game.Stats().frames != static_cast<u64>(options.frames) || !transform) {
                AETHER_LOG_ERROR("Player", "Jump Proof needs the full replay and exactly one Player with a finite Transform");
            } else {
                const auto& pos = transform->position;
                const bool passed = pos.x >= target.min_x && pos.x <= target.max_x &&
                                    pos.y >= target.min_y && pos.y <= target.max_y;
                jump_result = {{"status", passed ? "pass" : "missed"}, {"frames", game.Stats().frames},
                               {"position", {pos.x, pos.y, pos.z}}};
            }
        }
        if (!options.record_jump_route.empty()) {
            const auto* transform = JumpProofPlayer(game);
            if (!transform || game.Stats().frames != static_cast<u64>(options.frames)) {
                AETHER_LOG_ERROR("Player", "Route recording needs the full run and exactly one Player with a finite Transform");
            } else {
                constexpr f64 margin = 0.25;
                const auto& p = transform->position;
                recorded_route = {{"frames", game.Stats().frames}, {"events", std::move(recorded_events)},
                                  {"scene", proof_scene}, {"fixed_hz", manifest.fixed_timestep_hz},
                                  {"target", {{"min_x", p.x - margin}, {"max_x", p.x + margin},
                                              {"min_y", p.y - margin}, {"max_y", p.y + margin}}}};
            }
        }
        game.EndPlay();
        if (network_failed) return 1;
        if (!options.screenshot.empty() && (!screenshot_written || screenshot_failed)) return 4;
        // Settings are written only if the game changed them: a damaged file
        // isn't overwritten by a run that never touched it.
        if (settings_changed()) {
            for (const std::string& w : game.Settings().Save().warnings) AETHER_LOG_WARN("Player", "%s", w.c_str());
        }
        const GameStats s = game.Stats();
        AETHER_LOG_INFO("Player", "Ran %llu frames (%.2f s of game time, %llu fixed steps)",
                        static_cast<unsigned long long>(s.frames), s.time,
                        static_cast<unsigned long long>(s.fixed_steps));
        for (const std::string& e : game.ScriptErrors()) AETHER_LOG_ERROR("Player", "script: %s", e.c_str());
        for (const std::string& e : game.BlueprintErrors()) AETHER_LOG_ERROR("Player", "blueprint: %s", e.c_str());
        if (s.script_errors + s.blueprint_errors > 0) return 3; // the game ran with errors
        if (!options.record_jump_route.empty()) {
            if (recorded_route.is_null()) return 1;
            const std::string data = recorded_route.dump(2) + "\n";
            std::FILE* out = std::fopen(options.record_jump_route.c_str(), "wbx");
            if (!out) {
                AETHER_LOG_ERROR("Player", "Couldn't create the new route file");
                return 2;
            }
            const bool written = std::fwrite(data.data(), 1, data.size(), out) == data.size();
            const bool closed = std::fclose(out) == 0;
            if (!written || !closed) {
                AETHER_LOG_ERROR("Player", "The route file could not be written completely");
                return 1;
            }
        }
        if (!options.jump_proof.empty()) {
            if (jump_result.is_null()) return 1;
            const auto json = jump_result.dump();
            log.WriteResult("Jump Proof: " + json);
            std::printf("Jump Proof: %s\n", json.c_str());
            if (jump_result.at("status") == "missed") return 5;
        }
    } catch (const std::exception& e) {
        AETHER_LOG_ERROR("Player", "%s", e.what());
        if (CrashHandler::Installed())
            CrashHandler::WriteReport(std::string("handled runtime exception: ") + e.what());
        return 1;
    }
    CrashHandler::Uninstall();
    return 0;
}
