// aether_package: cooks a project and stages it with the player as a folder
// that runs on its own (Phase 25 step 5, docs/manual/06-packaging.md).
//
//   aether_package <project.aproject> --out <dir> [--config debug|development|shipping]
//                   [--player <aether_player>] [--strict] [--clusters] [--verbose]
//                   [--always <path-or-folder/>]... [--pak-name Game]
//                   [--compression auto|lz4|zstd|none] [--key <64 hex digits>]
//
// The editor's Build and Package window runs the same engine call
// (cook::Package); this is that path without the window, so a scripted or CI
// build can produce a runnable package instead of hand-assembling one. The
// player is found the same way the editor finds it -- beside this executable,
// else the one this engine was built with -- so a build tree needs no
// arguments beyond the project and the destination.
//
// The package is left exactly as a runnable folder:
//   <dir>/<Project>[.exe]         the player, named for the project
//   <dir>/*.dll                   the player's DLLs (Windows)
//   <dir>/Paks/<pak>.apak         the cooked content, with CookManifest.json
//   <dir>/PackageManifest.json    sizes and CRC-32s, verified after staging
#include "../pak_compression_cli.h"

#include "aether/cook/package.h"
#include "aether/platform/process.h"

#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#endif

using namespace aether;

namespace {

int Usage() {
    std::fprintf(stderr,
                 "usage: aether_package <project.aproject> --out <dir> [--config debug|development|shipping]\n"
                 "                    [--player <aether_player>] [--strict] [--clusters] [--verbose]\n"
                 "                    [--always <path-or-folder/>]... [--pak-name Game]\n"
                 "                    [--compression auto|lz4|zstd|none] [--key <64 hex digits>]\n"
                 "                    [--smoke [--smoke-frames <n>] [--smoke-timeout <seconds>]]\n");
    return 2;
}

bool ParsePositiveInt(std::string_view text, int& value) {
    const char* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end && value > 0;
}

// Claim a fresh directory atomically. Never delete a directory already owned
// by another smoke run (or anything else under the system temp directory).
struct SmokeDirectory {
    std::filesystem::path path;
    ~SmokeDirectory() {
        if (path.empty()) return;
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

constexpr const char* kSmokeKeyVariable = "AETHER_PAK_KEY";

bool SetSmokeKey(const char* value) {
#if defined(_WIN32)
    return SetEnvironmentVariableA(kSmokeKeyVariable, value) != 0;
#else
    return (value ? setenv(kSmokeKeyVariable, value, 1) : unsetenv(kSmokeKeyVariable)) == 0;
#endif
}

// This CLI starts its smoke player after the cook completes. Pass the key
// only in the child's inherited environment, not on its command line.
class SmokeKeyEnvironment {
public:
    bool Install(const pak::PakKey& key) {
        if (const char* old = std::getenv(kSmokeKeyVariable)) previous_ = old;
        installed_ = SetSmokeKey(key.ToHex().c_str());
        return installed_;
    }
    ~SmokeKeyEnvironment() {
        if (installed_) SetSmokeKey(previous_ ? previous_->c_str() : nullptr);
    }

private:
    std::optional<std::string> previous_;
    bool installed_ = false;
};

// An absolute executable and empty working directory exercise the package's
// own data discovery even when --out was relative.
int RunSmokeTest(const std::filesystem::path& game, int frames, int timeout_seconds,
                 const std::optional<pak::PakKey>& key) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path program = fs::absolute(game, ec);
    if (ec) {
        std::fprintf(stderr, "aether_package: couldn't resolve the packaged game path: %s\n", ec.message().c_str());
        return -1;
    }
    fs::path base = fs::temp_directory_path(ec);
    if (!ec) base = fs::absolute(base, ec);
    SmokeDirectory scratch;
    for (unsigned i = 0; !ec && i < 256; ++i) {
        fs::path candidate = base / ("aether-package-smoke-" + std::to_string(i));
        if (fs::create_directory(candidate, ec)) {
            scratch.path = std::move(candidate);
            break;
        }
        if (ec == std::errc::file_exists) ec.clear();
    }
    if (scratch.path.empty()) {
        std::fprintf(stderr, "aether_package: couldn't create a smoke test directory: %s\n",
                     ec ? ec.message().c_str() : "all scratch slots are occupied");
        return -1;
    }
    platform::ChildProcess process;
    std::string error;
    const fs::path log_path = scratch.path / "player.log";
    const std::vector<std::string> args = {"--headless", "--frames", std::to_string(frames), "--report",
                                          "--log-file", log_path.string(),
                                          "--user-dir", (scratch.path / "user").string()};
    {
        SmokeKeyEnvironment child_key;
        if (key && !child_key.Install(*key)) {
            std::fprintf(stderr, "aether_package: couldn't provide the package key to the smoke player\n");
            return -1;
        }
        if (!process.Start(program, args, scratch.path, &error)) {
            std::fprintf(stderr, "aether_package: couldn't start the packaged game: %s\n", error.c_str());
            return -1;
        }
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(timeout_seconds);
    while (process.Running()) {
        if (std::chrono::steady_clock::now() >= deadline) {
            process.Kill();
            std::fprintf(stderr, "aether_package: the packaged game smoke test timed out after %d second(s)\n",
                         timeout_seconds);
            return -1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (const int code = process.ExitCode(); code != 0) return code;

    // A clean exit by itself does not mean the game completed the smoke run.
    // Read the Shipping-safe player result from this run's own scratch log.
    const std::string expected = "[RESULT] Simulation frames: " + std::to_string(frames);
    std::ifstream log(log_path);
    bool matched = false;
    for (std::string line; std::getline(log, line);) {
        if (!line.starts_with("[RESULT] Simulation frames: ")) continue;
        if (matched || line != expected) {
            matched = false;
            break;
        }
        matched = true;
    }
    if (!matched || !log.eof() || log.bad()) {
        std::fprintf(stderr, "aether_package: expected exactly %d simulation frames in the smoke report\n", frames);
        return -1;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) return Usage();

    cook::PackageOptions options;
    options.cook.project_file = argv[1];
    bool verbose = false;
    bool smoke = false;
    std::string_view smoke_option;
    int smoke_frames = 3;
    int smoke_timeout = 60;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        const bool has_value = i + 1 < argc;
        if (arg == "--out" && has_value) {
            options.output_dir = argv[++i];
        } else if (arg == "--config" && has_value) {
            if (!cook::ParseConfiguration(argv[++i], options.cook.configuration)) return Usage();
        } else if (arg == "--player" && has_value) {
            options.player_executable = argv[++i];
        } else if (arg == "--always" && has_value) {
            options.cook.always_cook.push_back(argv[++i]);
        } else if (arg == "--pak-name" && has_value) {
            options.cook.pak_name = argv[++i];
        } else if (arg == "--compression" && has_value) {
            if (!tools::ParsePakCompression("aether_package", argv[++i], options.cook.compression)) return 2;
        } else if (arg == "--clusters") {
            options.cook.cook_clusters = true;
        } else if (arg == "--strict") {
            options.cook.strict_validation = true;
        } else if (arg == "--key" && has_value) {
            pak::PakKey key;
            if (!pak::PakKey::FromHex(argv[++i], key)) {
                std::fprintf(stderr, "aether_package: --key takes 64 hex digits\n");
                return 2;
            }
            options.cook.encryption_key = key;
        } else if (arg == "--verbose") {
            verbose = true;
        } else if (arg == "--smoke") {
            smoke = true;
        } else if (arg == "--smoke-frames" && has_value) {
            if (!ParsePositiveInt(argv[++i], smoke_frames)) return Usage();
            smoke_option = "--smoke-frames";
        } else if (arg == "--smoke-timeout" && has_value) {
            if (!ParsePositiveInt(argv[++i], smoke_timeout)) return Usage();
            smoke_option = "--smoke-timeout";
        } else {
            return Usage();
        }
    }
    if (!smoke && !smoke_option.empty()) {
        std::fprintf(stderr, "aether_package: %.*s requires --smoke\n",
                     static_cast<int>(smoke_option.size()), smoke_option.data());
        return 2;
    }
    if (options.output_dir.empty()) return Usage();

    // A failure here names what is wrong with the project, the destination, or
    // the player it would stage; the editor reports the same string.
    const cook::PackageReport report = cook::Package(options);
    for (const std::string& warning : report.cook.warnings) std::printf("warning: %s\n", warning.c_str());
    if (!report.ok) {
        std::fprintf(stderr, "aether_package: %s\n", report.error.c_str());
        if (report.error.find("aether_player") != std::string::npos) {
            std::fprintf(stderr, "               build the player target, or pass --player <path>\n");
        }
        return 1;
    }

    if (verbose) {
        for (const cook::CookedAsset& asset : report.cook.assets) {
            std::printf("  %-10s %8llu  %s%s\n", asset.importer.c_str(),
                        static_cast<unsigned long long>(asset.bytes), asset.path.c_str(),
                        asset.imported ? " +imported" : "");
        }
        for (const std::filesystem::path& copied : report.copied) {
            std::printf("  staged     %s\n", copied.string().c_str());
        }
    }

    std::printf("%s (%s): %zu assets, %zu files, %zu skipped\n", report.game_executable.string().c_str(),
                cook::ConfigurationName(options.cook.configuration), report.cook.assets.size(),
                report.cook.extra_files.size(), report.cook.skipped);
    std::printf("paks:     %s\n", report.paks_dir.string().c_str());
    std::printf("manifest: %s\n", report.manifest_file.string().c_str());
    std::printf("staged %zu file(s) beside the player; run %s to play\n", report.copied.size(),
                report.game_executable.string().c_str());
    if (smoke) {
        const int code = RunSmokeTest(report.game_executable, smoke_frames, smoke_timeout, options.cook.encryption_key);
        if (code != 0) {
            std::fprintf(stderr, "aether_package: the packaged game did not run (%d frames, exit code %d)\n", smoke_frames, code);
            return 1;
        }
        std::printf("smoke test: the packaged game ran %d frame(s)\n", smoke_frames);
    }
    return 0;
}
