#include "aether/assets/png_writer.h"
#include "aether/core/log.h"
#include "aether/cook/cooker.h"
#include "aether/gfx/rhi/command_list.h"
#include "aether/gfx/rhi/device.h"
#include "aether/player/game.h"
#include "aether/platform/window.h"
#include "aether/pak/pak.h"
#include "aether/ui/basic.h"
#include "aether/ui/controls.h"
#include "aether/ui/font.h"
#include "aether/ui/layout_file.h"
#include "aether/ui/panels.h"
#include "aether/ui/viewport.h"
#include "aether/player/scene_renderer.h"
#include "aether/player/user_paths.h"
#include "aether/project/project.h"
#include "aether/reflection/serialize.h"
#include "test_framework.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace aether;
namespace fs = std::filesystem;
namespace rhi = aether::gfx::rhi;

// The player's whole frame (SceneRenderer: clustered lights, cascaded shadows, sky and image-based lighting, HDR, bloom, temporal anti-aliasing,
// tone mapping) on D3D12 and on Vulkan, from one cooked project, compared. Each of those was once missing or wrong on Vulkan alone (the sky
// shader's push constants, the light buffer's binding, mip levels, the viewport's flip); a screenshot caught each, and this does instead.
// Set AETHER_PARITY_OUT to a directory to keep the two frames (BMP).

namespace {

reflect::Json SceneEntity(reflect::Json components) { return {{"guid", assets::ToString(assets::NewAssetGuid())}, {"components", std::move(components)}}; }

reflect::Json TransformJson(std::initializer_list<f32> position, std::initializer_list<f32> rotation = {0, 0, 0, 1}, f32 scale = 1.0f) {
    return {{"$v", 1}, {"position", position}, {"rotation", rotation}, {"scale", {scale, scale, scale}}};
}

reflect::Json Cube(const char* model, std::initializer_list<f32> position, std::initializer_list<f32> rotation, f32 scale) {
    return SceneEntity({{"Transform", TransformJson(position, rotation, scale)},
                        {"ModelRenderer", {{"$v", 1}, {"model", ""}, {"asset_path", model}}}});
}

// Renders `frames` frames of the cooked project on `backend` and returns the last one (RGBA8); empty when the backend is unavailable.
std::vector<u8> RenderProject(rhi::Backend backend, const fs::path& root, const fs::path& pak_file, u32 width, u32 height, u32 frames) {
    if (!rhi::IsBackendAvailable(backend)) return {};
    std::unique_ptr<rhi::IDevice> device;
    try {
        device = rhi::CreateDevice(backend, false);
    } catch (const std::exception&) {
    }
    if (!device) return {};
    player::GamePackage package;
    std::string error;
    AETHER_CHECK(package.Mount(pak_file.string(), 0, &error) && package.LoadManifest(&error));
    player::Game game(package);
    game.SetUserPaths(player::ResolveUserPaths("BackendParity", root / (backend == rhi::Backend::Vulkan ? "user_vk" : "user_dx")));
    AETHER_CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    std::unique_ptr<rhi::ISwapChain> target = device->CreateSwapChain(nullptr, width, height, 2);
    std::vector<u8> pixels;
    {
        player::SceneRenderer renderer(*device, *target, package);
        std::unique_ptr<rhi::ICommandList> cmd = device->CreateCommandList();
        for (u32 frame = 0; frame < frames; ++frame) {
            game.Tick(1.0f / 60.0f);
            target->AcquireNextImage();
            cmd->Reset();
            renderer.Draw(game, *cmd, frame % 2);
            cmd->Close();
            device->WaitForFence(device->Submit(*cmd, target.get()));
            if (frame + 1 == frames) AETHER_CHECK(target->ReadBack(pixels) && pixels.size() == static_cast<usize>(width) * height * 4);
            target->Present(false);
        }
    }
    return pixels;
}

void WriteBmp(const fs::path& path, u32 width, u32 height, const std::vector<u8>& rgba) {
    std::ofstream file(path, std::ios::binary);
    const u32 size = 54 + width * height * 4;
    const u8 header[54] = {'B', 'M', u8(size), u8(size >> 8), u8(size >> 16), u8(size >> 24), 0, 0, 0, 0, 54, 0, 0, 0, 40, 0, 0, 0,
                           u8(width), u8(width >> 8), u8(width >> 16), u8(width >> 24), u8(height), u8(height >> 8), u8(height >> 16), u8(height >> 24),
                           1, 0, 32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0};
    file.write(reinterpret_cast<const char*>(header), sizeof(header));
    for (u32 y = height; y-- > 0;) {
        for (u32 x = 0; x < width; ++x) {
            const u8* p = &rgba[(static_cast<usize>(y) * width + x) * 4];
            const u8 bgra[4] = {p[2], p[1], p[0], 255};
            file.write(reinterpret_cast<const char*>(bgra), 4);
        }
    }
}

} // namespace

AETHER_TEST(Player_AWholeFrameLooksTheSameOnD3D12AndVulkan) {
    if (!rhi::IsBackendAvailable(rhi::Backend::D3D12) || !rhi::IsBackendAvailable(rhi::Backend::Vulkan)) return;

    const fs::path root = fs::temp_directory_path() / "aether_backend_parity" / assets::ToString(assets::NewAssetGuid());
    fs::create_directories(root / "Content/models");
    fs::create_directories(root / "Content/Scenes");
    const fs::path games = fs::path(AETHER_REPO_ASSETS_DIR).parent_path() / "games/AETHER-01";
    for (const char* name : {"aether_greybox_core.gltf", "aether_greybox_armor.gltf", "aether_greybox_rifle.gltf", "test_cube.bin"}) {
        fs::copy_file(games / "Content/models" / name, root / "Content/models" / name, fs::copy_options::overwrite_existing);
    }
    reflect::Json project = reflect::Json::parse(std::ifstream(games / "AETHER-01.aproject"));
    project["name"] = "BackendParity";
    project["startup_scene"] = "Scenes/Main.ascene";
    project["always_cook"] = reflect::Json::array();
    std::ofstream(root / "BackendParity.aproject") << project.dump(2);

    // A camera looking down a little at a floor (a flattened cube) with three cubes on it; the sun (with shadows), a sky light (the
    // procedural sky), and a red point light beside the middle cube.
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", {
        SceneEntity({{"Transform", TransformJson({0.0f, 1.6f, 4.2f}, {-0.16f, 0.0f, 0.0f, 0.987f})},
                     {"Camera", {{"$v", 1}, {"projection", "Perspective"}, {"fov_degrees", 50.0f}, {"near_plane", 0.1f}, {"far_plane", 100.0f},
                                 {"ortho_height", 10.0f}, {"priority", 0}}}}),
        SceneEntity({{"Transform", TransformJson({0, 0, 0}, {-0.4f, 0.35f, 0.15f, 0.83f})},
                     {"DirectionalLight", {{"$v", 1}, {"color", {1.0f, 0.95f, 0.88f}}, {"intensity", 3.0f}, {"cast_shadows", true}}}}),
        SceneEntity({{"Transform", TransformJson({0, 0, 0})},
                     {"SkyLight", {{"$v", 1}, {"color", {1.0f, 1.0f, 1.0f}}, {"intensity", 1.0f}, {"environment", ""},
                                   {"environment_rotation_degrees", 0.0f}}}}),
        SceneEntity({{"Transform", TransformJson({0.5f, 0.7f, 1.1f})},
                     {"PointLight", {{"$v", 1}, {"color", {1.0f, 0.15f, 0.05f}}, {"intensity", 60.0f}, {"range", 8.0f}, {"cast_shadows", false}}}}),
        Cube("models/aether_greybox_rifle.gltf", {0.0f, -0.3f, 0.0f}, {0, 0, 0, 1}, 12.0f), // the floor
        Cube("models/aether_greybox_core.gltf", {-1.2f, 0.6f, 0.0f}, {0.0f, 0.38f, 0.0f, 0.92f}, 3.0f),
        Cube("models/aether_greybox_armor.gltf", {0.0f, 0.55f, 0.3f}, {0.0f, -0.2f, 0.0f, 0.98f}, 0.3f),
        Cube("models/aether_greybox_core.gltf", {1.3f, 0.6f, -0.5f}, {0.0f, 0.1f, 0.0f, 0.99f}, 3.0f)}}};
    std::ofstream(root / "Content/Scenes/Main.ascene") << scene.dump(2);

    cook::CookOptions options;
    options.project_file = root / "BackendParity.aproject";
    options.output_dir = root / "cooked";
    const auto cooked = cook::Cook(options);
    AETHER_CHECK(cooked.ok);
    if (!cooked.ok) return;

    constexpr u32 kWidth = 480, kHeight = 270, kFrames = 12;
    const std::vector<u8> dx = RenderProject(rhi::Backend::D3D12, root, cooked.pak_file, kWidth, kHeight, kFrames);
    const std::vector<u8> vk = RenderProject(rhi::Backend::Vulkan, root, cooked.pak_file, kWidth, kHeight, kFrames);
    AETHER_CHECK(dx.size() == static_cast<usize>(kWidth) * kHeight * 4 && vk.size() == dx.size());
    if (dx.size() != vk.size() || dx.empty()) return;
    if (const char* out = std::getenv("AETHER_PARITY_OUT")) {
        fs::create_directories(out);
        WriteBmp(fs::path(out) / "player_frame_d3d12.bmp", kWidth, kHeight, dx);
        WriteBmp(fs::path(out) / "player_frame_vulkan.bmp", kWidth, kHeight, vk);
    }

    double total_difference = 0.0;
    usize far_pixels = 0;
    for (usize i = 0; i < dx.size(); i += 4) {
        int difference = 0;
        for (usize c = 0; c < 3; ++c) difference = std::max(difference, std::abs(static_cast<int>(dx[i + c]) - static_cast<int>(vk[i + c])));
        total_difference += difference;
        if (difference > 48) ++far_pixels;
    }
    const usize pixels = dx.size() / 4;
    const double mean_difference = total_difference / static_cast<double>(pixels);
    const double far_fraction = static_cast<double>(far_pixels) / static_cast<double>(pixels);
    std::printf("    mean difference %.2f / 255, %.2f%% of pixels over 48\n", mean_difference, 100.0 * far_fraction);
    AETHER_CHECK(mean_difference < 3.0);
    AETHER_CHECK(far_fraction < 0.01);

    // Parity of a frame with nothing in it would pass, so the frame has to show the features the two backends are being compared on.
    const auto brightness = [&](const std::vector<u8>& image, u32 x, u32 y) {
        const u8* p = &image[(static_cast<usize>(y) * kWidth + x) * 4];
        return (static_cast<int>(p[0]) + p[1] + p[2]) / 3;
    };
    for (const std::vector<u8>* image : {&dx, &vk}) {
        // The sky: a gradient down the left edge, from the zenith to the horizon (the HDR background pass and the sky's environment).
        AETHER_CHECK(std::abs(brightness(*image, 8, 4) - brightness(*image, 8, 100)) > 15);
        // The red point light: pixels clearly redder than they are green or blue (the clustered light buffer).
        usize red = 0, dark = 0;
        for (usize i = 0; i < image->size(); i += 4) {
            const int r = (*image)[i], g = (*image)[i + 1], b = (*image)[i + 2];
            if (r > g + 20 && r > b + 20) ++red;
            if (r + g + b < 150) ++dark; // shadow and unlit sides, on the floor and the cubes
        }
        AETHER_CHECK(red > 50);
        AETHER_CHECK(dark > 200);
    }
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

namespace {

void SetEnvironmentVariableForTest(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value); // an empty value removes it
#else
    if (*value != '\0') setenv(name, value, 1);
    else unsetenv(name);
#endif
}

} // namespace

// A packaged sky's cooked environment (Cooked/<guid>.aenv) lights and draws exactly like the one the player prefilters from the .hdr at load,
// and the player takes it when it is there.
AETHER_TEST(Player_ACookedSkyLooksTheSameAsOnePrefilteredAtLoad) {
    const rhi::Backend backend = rhi::IsBackendAvailable(rhi::Backend::D3D12) ? rhi::Backend::D3D12 : rhi::Backend::Vulkan;
    if (!rhi::IsBackendAvailable(backend)) return;

    const fs::path root = fs::temp_directory_path() / "aether_cooked_sky" / assets::ToString(assets::NewAssetGuid());
    fs::create_directories(root / "Content/models");
    fs::create_directories(root / "Content/Scenes");
    fs::create_directories(root / "Content/skies");
    const fs::path games = fs::path(AETHER_REPO_ASSETS_DIR).parent_path() / "games/AETHER-01";
    for (const char* name : {"aether_greybox_core.gltf", "test_cube.bin"}) {
        fs::copy_file(games / "Content/models" / name, root / "Content/models" / name, fs::copy_options::overwrite_existing);
    }
    // A 256 x 128 Radiance sky, flat scanlines: a blue-to-orange gradient with a bright sun patch.
    constexpr u32 kSkyWidth = 256, kSkyHeight = 128;
    std::string hdr = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 128 +X 256\n";
    for (u32 y = 0; y < kSkyHeight; ++y) {
        for (u32 x = 0; x < kSkyWidth; ++x) {
            const bool sun = x >= 150 && x < 160 && y >= 40 && y < 50;
            const int red = sun ? 250 : 40 + static_cast<int>(y) * 1, blue = sun ? 180 : 200 - static_cast<int>(y) * 1;
            for (const int b : {red, 100, blue, sun ? 140 : 128}) hdr.push_back(static_cast<char>(b));
        }
    }
    std::ofstream(root / "Content/skies/sky.hdr", std::ios::binary) << hdr;
    reflect::Json project = reflect::Json::parse(std::ifstream(games / "AETHER-01.aproject"));
    project["name"] = "BackendParity";
    project["startup_scene"] = "Scenes/Main.ascene";
    project["always_cook"] = reflect::Json::array();
    std::ofstream(root / "BackendParity.aproject") << project.dump(2);
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", {
        SceneEntity({{"Transform", TransformJson({0.0f, 1.0f, 3.0f})},
                     {"Camera", {{"$v", 1}, {"projection", "Perspective"}, {"fov_degrees", 70.0f}, {"near_plane", 0.1f}, {"far_plane", 100.0f},
                                 {"ortho_height", 10.0f}, {"priority", 0}}}}),
        SceneEntity({{"Transform", TransformJson({0, 0, 0})},
                     {"SkyLight", {{"$v", 1}, {"color", {1.0f, 1.0f, 1.0f}}, {"intensity", 1.0f}, {"environment", "skies/sky.hdr"},
                                   {"environment_rotation_degrees", 0.0f}}}}),
        Cube("models/aether_greybox_core.gltf", {0.0f, 1.0f, 0.0f}, {0.0f, 0.3f, 0.0f, 0.95f}, 4.0f)}}};
    std::ofstream(root / "Content/Scenes/Main.ascene") << scene.dump(2);

    cook::CookOptions options;
    options.project_file = root / "BackendParity.aproject";
    options.output_dir = root / "cooked";
    const auto cooked = cook::Cook(options);
    AETHER_CHECK(cooked.ok);
    if (!cooked.ok) return;

    constexpr u32 kWidth = 320, kHeight = 180, kFrames = 6;
    const auto render = [&](const char* cooked_sky, bool& took_cooked_path, bool& prefiltered) {
        SetEnvironmentVariableForTest("AETHER_RENDER_COOKED_SKY", cooked_sky);
        bool cooked_line = false, prefilter_line = false;
        const int sink = Logger::Instance().AddSink([&](const LogLine& line) {
            if (line.message.find("Sky environment 'skies/sky.hdr'") == std::string::npos) return;
            if (line.message.find("cooked, loaded") != std::string::npos) cooked_line = true;
            if (line.message.find("prefiltered in") != std::string::npos) prefilter_line = true;
        });
        std::vector<u8> pixels = RenderProject(backend, root, cooked.pak_file, kWidth, kHeight, kFrames);
        Logger::Instance().RemoveSink(sink);
        took_cooked_path = cooked_line;
        prefiltered = prefilter_line;
        return pixels;
    };
    bool used_cooked = false, prefiltered = false, used_cooked_off = false, prefiltered_off = false;
    const std::vector<u8> with_cooked = render("", used_cooked, prefiltered);
    const std::vector<u8> without = render("0", used_cooked_off, prefiltered_off);
    SetEnvironmentVariableForTest("AETHER_RENDER_COOKED_SKY", "");
    AETHER_CHECK(used_cooked && !prefiltered);          // the cooked environment, no prefilter
    AETHER_CHECK(!used_cooked_off && prefiltered_off);  // switched off: the .hdr prefiltered at load
    AETHER_CHECK(with_cooked.size() == static_cast<usize>(kWidth) * kHeight * 4 && without.size() == with_cooked.size());
    if (with_cooked.size() == without.size()) {
        AETHER_CHECK(with_cooked == without); // the same pixels, not close ones: the cooked data is what the prefilter makes
        // And the frame has the sky in it: not one flat colour.
        int lowest = 255, highest = 0;
        for (usize i = 0; i < with_cooked.size(); i += 4) {
            lowest = std::min<int>(lowest, with_cooked[i + 2]);
            highest = std::max<int>(highest, with_cooked[i + 2]);
        }
        AETHER_CHECK(highest - lowest > 40);
    }
    std::error_code ignored;
    fs::remove_all(root, ignored);
}

AETHER_TEST(Player_PackagedHudUploadsNewGlyphsAndKeepsEarlierQuadsAfterAtlasGrowth) {
    const rhi::Backend backend = rhi::IsBackendAvailable(rhi::Backend::Vulkan) ? rhi::Backend::Vulkan : rhi::Backend::D3D12;
    if (!rhi::IsBackendAvailable(backend)) AETHER_SKIP("Vulkan and D3D12 are not built");

    const auto dir = fs::temp_directory_path() / "aether_dynamic_hud" / assets::ToString(assets::NewAssetGuid());
    fs::create_directories(dir);
    const auto font_path = fs::path(AETHER_REPO_ASSETS_DIR) / "fonts/Roboto-Medium.ttf";
    auto font = ui::SdfFont::FromFile(font_path.string());
    if (!font || !font->HasGlyph(0x03A9)) { AETHER_CHECK(false); return; }
    for (u32 cp = 32; cp <= 126; ++cp) (void)font->GlyphOf(cp, 48);
    (void)font->GlyphOf(0xFFFD, 48); // startup may also rasterize the replacement glyph
    const std::string new_glyph = "\xCE\xA9"; // Omega, covered by the fixture but not the ASCII seed
    const int before = font->AtlasHeight();
    font->Prewarm(new_glyph);
    AETHER_CHECK(font->AtlasHeight() == before); // exercise an upload without resizing first
    std::string growth;
    for (u32 cp = 0x00A1; cp <= 0x0513; ++cp) {
        if (cp == 0x03A9 || !font->HasGlyph(cp)) continue;
        growth.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        growth.push_back(static_cast<char>(0x80 | (cp & 63)));
    }
    font->Prewarm(growth);
    AETHER_CHECK(font->AtlasHeight() > before); // the hint introduces enough new glyphs to grow the atlas

    ui::Canvas hud;
    auto* original = hud.Add<ui::Text>("A");
    original->slot.position = {12, 12};
    original->slot.size = {56, 44};
    original->size = 32;
    original->color = {1, 1, 1, 1};
    auto* dynamic = hud.Add<ui::Text>("");
    dynamic->name = "Dynamic";
    dynamic->slot.position = {76, 12};
    dynamic->slot.size = {60, 44};
    dynamic->size = 32;
    dynamic->color = {1, 1, 1, 1};
    auto* input = hud.Add<ui::TextInput>();
    input->name = "LateHint";
    input->slot.position = {12, 62};
    input->slot.size = {126, 26};
    input->slot.z = 1; // its hint first rasterizes during paint, after both labels have emitted their quads
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", {SceneEntity({
        {"WidgetComponent", {{"layout", "UI/Probe.aui"}, {"z", 0}, {"visible", true}}}})}}};
    const reflect::Json manifest = {{"$type", "CookManifest"}, {"$version", 1}, {"project", "FontProbe"},
        {"configuration", "Shipping"}, {"startup_scene", "Scenes/Probe.ascene"}, {"fixed_timestep_hz", 60.0},
        {"gravity", {0.0, -9.81, 0.0}}, {"layers", {"Default"}}, {"collision_matrix", reflect::Json::array()},
        {"assets", reflect::Json::array()}, {"files", reflect::Json::array()}};
    pak::PakWriter writer;
    const auto pak_file = dir / "Game.apak";
    if (!writer.Add("Manifest.json", manifest.dump()) || !writer.Add("Content/Scenes/Probe.ascene", scene.dump()) ||
        !writer.Add("Content/UI/Probe.aui", ui::SaveLayout(hud)) || !writer.AddFile("Content/fonts/Roboto-Medium.ttf", font_path.string()) ||
        !writer.Write(pak_file.string())) { AETHER_CHECK(false); return; }

    player::GamePackage package;
    if (!package.Mount(pak_file.string()) || !package.LoadManifest()) { AETHER_CHECK(false); return; }
    player::Game game(package);
    if (!game.LoadStartupScene()) { AETHER_CHECK(false); return; }
    game.BeginPlay();
    game.Tick(1.0f / 60.0f);
    auto* label = game.Ui() ? dynamic_cast<ui::Text*>(game.Ui()->Find("Dynamic")) : nullptr;
    auto* hint = game.Ui() ? dynamic_cast<ui::TextInput*>(game.Ui()->Find("LateHint")) : nullptr;
    if (!label || !hint) { AETHER_CHECK(false); return; }

    game.Ui()->scale_settings.rule = ui::ScaleSettings::Rule::None;
    hint->style.hint = {1, 1, 1, 1};

    constexpr u32 w = 160, h = 96;
    auto device = rhi::CreateDevice(backend, false);
    auto target = device->CreateSwapChain(nullptr, w, h, 2);
    player::SceneRenderer renderer(*device, *target, package);
    auto cmd = device->CreateCommandList();
    const auto render = [&](u32 frame) {
        std::vector<u8> pixels;
        target->AcquireNextImage();
        cmd->Reset();
        renderer.Draw(game, *cmd, frame % 2);
        cmd->Close();
        device->WaitForFence(device->Submit(*cmd, target.get()));
        AETHER_CHECK(target->ReadBack(pixels) && pixels.size() == w * h * 4);
        target->Present(false);
        return pixels;
    };
    const auto ink = [](const std::vector<u8>& data, u32 x0, u32 x1, u32 y0 = 0, u32 y1 = 58) {
        std::vector<u32> mask;
        if (data.size() != w * h * 4) return mask;
        for (u32 y = y0; y < y1; ++y) {
            for (u32 x = x0; x < x1; ++x) {
                const u32 pixel = y * w + x;
                const u8* p = data.data() + pixel * 4;
                if (p[0] > 170 && p[1] > 170 && p[2] > 170) mask.push_back(pixel);
            }
        }
        return mask;
    };
    const auto initial = render(0);
    const auto old_ink = ink(initial, 0, 68);
    AETHER_CHECK(old_ink.size() > 30 && ink(initial, 68, w).empty());
    label->text = new_glyph;
    const auto updated = render(1);
    const auto new_ink = ink(updated, 68, w);
    AETHER_CHECK(new_ink.size() > 30 && ink(updated, 0, 68) == old_ink);
    hint->hint = growth;
    const auto grown = render(2);
    std::printf("    HUD atlas probe: original=%zu, new=%zu, grown hint=%zu white pixels\n",
                old_ink.size(), new_ink.size(), ink(grown, 0, w, 62, h).size());
    AETHER_CHECK(ink(updated, 0, w, 62, h).empty() && ink(grown, 0, w, 62, h).size() > 10);
    AETHER_CHECK(ink(grown, 0, 68) == old_ink && ink(grown, 68, w) == new_ink);
    const auto settled = render(3);
    AETHER_CHECK(ink(settled, 0, 68) == old_ink && ink(settled, 68, w) == new_ink);
    AETHER_CHECK(ink(settled, 0, w, 62, h) == ink(grown, 0, w, 62, h));
}

AETHER_TEST(Player_PackagedHudKeepsPaintedHitBoundsBetweenDraws) {
    const rhi::Backend backend = rhi::IsBackendAvailable(rhi::Backend::Vulkan) ? rhi::Backend::Vulkan : rhi::Backend::D3D12;
    if (!rhi::IsBackendAvailable(backend)) AETHER_SKIP("Vulkan and D3D12 are not built");

    const auto dir = fs::temp_directory_path() / "aether_hud_hit_metrics" / assets::ToString(assets::NewAssetGuid());
    fs::create_directories(dir);
    const auto font_path = fs::path(AETHER_REPO_ASSETS_DIR) / "fonts/Roboto-Medium.ttf";
    ui::Canvas hud;
    auto* play = hud.Add<ui::Button>();
    play->name = "Play";
    play->slot.position = {12, 12};
    play->slot.auto_size = true;
    play->Add<ui::Text>("WWWWWW")->size = 32;
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", {SceneEntity({
        {"WidgetComponent", {{"layout", "UI/Probe.aui"}, {"z", 0}, {"visible", true}}}})}}};
    const reflect::Json manifest = {{"$type", "CookManifest"}, {"$version", 1}, {"project", "HitMetrics"},
        {"configuration", "Shipping"}, {"startup_scene", "Scenes/Probe.ascene"}, {"fixed_timestep_hz", 60.0},
        {"gravity", {0.0, -9.81, 0.0}}, {"layers", {"Default"}}, {"collision_matrix", reflect::Json::array()},
        {"assets", reflect::Json::array()}, {"files", reflect::Json::array()}};
    pak::PakWriter writer;
    const auto pak_file = dir / "Game.apak";
    if (!writer.Add("Manifest.json", manifest.dump()) || !writer.Add("Content/Scenes/Probe.ascene", scene.dump()) ||
        !writer.Add("Content/UI/Probe.aui", ui::SaveLayout(hud)) || !writer.AddFile("Content/fonts/Roboto-Medium.ttf", font_path.string()) ||
        !writer.Write(pak_file.string())) { AETHER_CHECK(false); return; }

    player::GamePackage package;
    if (!package.Mount(pak_file.string()) || !package.LoadManifest()) { AETHER_CHECK(false); return; }
    int clicks = 0;
    player::Game game(package);
    if (!game.LoadStartupScene()) { AETHER_CHECK(false); return; }
    game.BeginPlay();
    constexpr f32 dt = 1.0f / 60.0f;
    constexpr u32 width = 320, height = 120;
    game.Tick(dt);
    auto* viewport = game.Ui();
    auto* button = viewport ? dynamic_cast<ui::Button*>(viewport->Find("Play")) : nullptr;
    if (!button) { AETHER_CHECK(false); return; }
    viewport->scale_settings.rule = ui::ScaleSettings::Rule::None;
    viewport->SetSize({width, height});
    game.Tick(dt);
    const ui::Rect headless = button->Geometry();
    const auto on_click = button->on_clicked;
    button->on_clicked = [on_click, &clicks] { if (on_click) on_click(); ++clicks; };

    ui::Rect painted;
    const auto click_edge = [&] {
        const f32 x = (headless.Right() + painted.Right()) * 0.5f;
        const f32 y = (painted.y + std::min(headless.Bottom(), painted.Bottom())) * 0.5f;
        auto& in = game.Input();
        in.SetPointer(0, x, y, true, true);
        in.SetButton(input::Key::MouseLeft, true);
        game.Tick(dt);
        in.SetPointer(0, x, y, false, true);
        in.SetButton(input::Key::MouseLeft, false);
        game.Tick(dt);
    };
    {
        auto device = rhi::CreateDevice(backend, false);
        if (!device) { AETHER_CHECK(false); return; }
        auto target = device->CreateSwapChain(nullptr, width, height, 2);
        if (!target) { AETHER_CHECK(false); return; }
        player::SceneRenderer renderer(*device, *target, package);
        auto cmd = device->CreateCommandList();
        target->AcquireNextImage();
        cmd->Reset();
        renderer.Draw(game, *cmd, 0);
        cmd->Close();
        device->WaitForFence(device->Submit(*cmd, target.get()));
        target->Present(false);
        painted = button->Geometry();
        AETHER_CHECK(painted.Right() > headless.Right() + 20);
        game.Tick(dt); // no draw: mouse input will hit the retained layout on the following tick
        std::printf("    HUD button right edge: headless %.1f, rendered %.1f, next tick %.1f\n",
                    headless.Right(), painted.Right(), button->Geometry().Right());
        AETHER_CHECK(button->Geometry().Right() == painted.Right());
        click_edge();
        AETHER_CHECK(clicks == 1);

        // Even a wheel notch not handled by the button asks the router
        // to relayout before the next pointer transition in the batch.
        const WindowEvent move{.type = WindowEventType::MouseMove,
            .x = (headless.Right() + painted.Right()) * 0.5f, .y = painted.y + 10.0f};
        const WindowEvent wheel{.type = WindowEventType::Scroll, .dy = -1};
        const WindowEvent down{.type = WindowEventType::Key, .key = input::Key::MouseLeft, .down = true};
        const WindowEvent up{.type = WindowEventType::Key, .key = input::Key::MouseLeft};
        const WindowEvent batch[] = {move, wheel, down, up};
        ApplyWindowEvents(batch, game.Input());
        game.Tick(dt);
        AETHER_CHECK(clicks == 2 && button->Geometry().Right() == painted.Right());
    }
    // The last displayed metrics remain usable even after the renderer and the GPU atlas have gone away.
    game.Tick(dt);
    click_edge();
    AETHER_CHECK(clicks == 3);
    game.EndPlay();
}

AETHER_TEST(Player_PackagedHudUsesFallbackGlyphsWithBothFacesPresent) {
    const rhi::Backend backend = rhi::IsBackendAvailable(rhi::Backend::Vulkan) ? rhi::Backend::Vulkan : rhi::Backend::D3D12;
    if (!rhi::IsBackendAvailable(backend)) AETHER_SKIP("Vulkan and D3D12 are not built");

    const auto assets = fs::path(AETHER_REPO_ASSETS_DIR);
    const auto primary = assets / "fonts/Roboto-Medium.ttf";
    // The repository fixture has two useful glyphs Roboto lacks. An explicit
    // probe can also use the real Noto face without requiring system fonts in CI.
    const char* khmer_font = std::getenv("AETHER_HUD_TEST_KHMER_FONT");
    const fs::path fallback = khmer_font ? fs::path(khmer_font) : assets.parent_path() / "games/LANTERNWAKE/assets/title.ttf";
    const u32 cp1 = khmer_font ? 0x17E3 : 0x0E3F;
    const u32 cp2 = khmer_font ? 0x17E4 : 0x052E;
    const auto utf8 = [](u32 cp) {
        if (cp < 0x800) return std::string{static_cast<char>(0xC0 | cp >> 6), static_cast<char>(0x80 | (cp & 63))};
        return std::string{static_cast<char>(0xE0 | cp >> 12), static_cast<char>(0x80 | ((cp >> 6) & 63)), static_cast<char>(0x80 | (cp & 63))};
    };
    const auto glyph1 = utf8(cp1), glyph2 = utf8(cp2);
    const auto regular = ui::SdfFont::FromFile(primary.string()), other = ui::SdfFont::FromFile(fallback.string());
    if (!regular || !other || regular->HasGlyph(cp1) || regular->HasGlyph(cp2) ||
        !other->HasGlyph(cp1) || !other->HasGlyph(cp2)) { AETHER_CHECK(false); return; }

    const auto dir = fs::temp_directory_path() / "aether_hud_fallback" / aether::assets::ToString(aether::assets::NewAssetGuid());
    fs::create_directories(dir);
    ui::Canvas hud;
    auto* latin = hud.Add<ui::Text>("A");
    latin->slot.position = {12, 12};
    latin->slot.size = {52, 50};
    latin->size = 36;
    auto* foreign = hud.Add<ui::Text>(glyph1);
    foreign->name = "Foreign";
    foreign->slot.position = {78, 12};
    foreign->slot.size = {62, 50};
    foreign->size = 36;
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", {SceneEntity({
        {"WidgetComponent", {{"layout", "UI/Probe.aui"}, {"z", 0}, {"visible", true}}}})}}};
    const reflect::Json manifest = {{"$type", "CookManifest"}, {"$version", 1}, {"project", "FallbackProbe"},
        {"configuration", "Shipping"}, {"startup_scene", "Scenes/Probe.ascene"}, {"fixed_timestep_hz", 60.0},
        {"gravity", {0.0, -9.81, 0.0}}, {"layers", {"Default"}}, {"collision_matrix", reflect::Json::array()},
        {"assets", reflect::Json::array()}, {"files", reflect::Json::array()}};

    constexpr u32 w = 160, h = 80;
    auto device = rhi::CreateDevice(backend, false);
    const auto draw = [&](const char* name, bool with_primary, bool invalid_primary, bool with_fallback) {
        std::array<std::vector<u8>, 2> frames;
        pak::PakWriter writer;
        const auto file = dir / name;
        if (!writer.Add("Manifest.json", manifest.dump()) || !writer.Add("Content/Scenes/Probe.ascene", scene.dump()) ||
            !writer.Add("Content/UI/Probe.aui", ui::SaveLayout(hud)) ||
            (with_primary && !writer.AddFile("Content/fonts/Roboto-Medium.ttf", primary.string())) ||
            (invalid_primary && !writer.Add("Content/fonts/Roboto-Medium.ttf", std::string("invalid font"))) ||
            (with_fallback && !writer.AddFile("Content/Fonts/NotoSansKhmer-Regular.ttf", fallback.string())) ||
            !writer.Write(file.string())) { AETHER_CHECK(false); return frames; }
        player::GamePackage package;
        if (!package.Mount(file.string()) || !package.LoadManifest()) { AETHER_CHECK(false); return frames; }
        player::Game game(package);
        if (!game.LoadStartupScene()) { AETHER_CHECK(false); return frames; }
        game.BeginPlay();
        game.Tick(1.0f / 60.0f);
        auto* label = game.Ui() ? dynamic_cast<ui::Text*>(game.Ui()->Find("Foreign")) : nullptr;
        if (!label) { AETHER_CHECK(false); return frames; }
        game.Ui()->scale_settings.rule = ui::ScaleSettings::Rule::None;
        auto target = device->CreateSwapChain(nullptr, w, h, 2);
        player::SceneRenderer renderer(*device, *target, package);
        auto cmd = device->CreateCommandList();
        for (u32 frame = 0; frame < frames.size(); ++frame) {
            if (frame == 1) label->text = glyph2;
            target->AcquireNextImage();
            cmd->Reset();
            renderer.Draw(game, *cmd, frame);
            cmd->Close();
            device->WaitForFence(device->Submit(*cmd, target.get()));
            AETHER_CHECK(target->ReadBack(frames[frame]) && frames[frame].size() == w * h * 4);
            target->Present(false);
        }
        return frames;
    };

    // Compare glyph shapes independent of the line baseline. The two faces
    // use different ascent metrics, and subpixel edge rounding can differ.
    const auto shape = [](const std::vector<u8>& pixels, u32 x0, u32 x1) {
        std::vector<u32> mask;
        if (pixels.size() != w * h * 4) return mask;
        u32 min_x = w, min_y = h;
        for (u32 y = 0; y < h; ++y) for (u32 x = x0; x < x1; ++x) {
            const u32 i = y * w + x;
            const u8* p = pixels.data() + i * 4;
            if (p[0] <= 170 || p[1] <= 170 || p[2] <= 170) continue;
            mask.push_back(i);
            min_x = std::min(min_x, x);
            min_y = std::min(min_y, y);
        }
        for (u32& i : mask) i -= min_y * w + min_x;
        return mask;
    };
    const auto overlap = [](const std::vector<u32>& a, const std::vector<u32>& b) {
        if (a.empty() || b.empty()) return 0.0;
        usize count = 0;
        for (u32 i : a) if (std::binary_search(b.begin(), b.end(), i)) ++count;
        return 2.0 * count / (a.size() + b.size());
    };

    const auto mixed = draw("mixed.apak", true, false, true);
    const auto only_primary = draw("primary.apak", true, false, false);
    const auto only_fallback = draw("fallback.apak", false, false, true);
    const auto corrupt_primary = draw("corrupt.apak", false, true, true);
    for (u32 frame = 0; frame < 2; ++frame) {
        const auto main = shape(only_primary[frame], 0, 71);
        const auto expected = shape(only_fallback[frame], 71, w);
        const auto observed = shape(mixed[frame], 71, w);
        const double agreement = overlap(observed, expected);
        const double replacement = overlap(observed, shape(only_primary[frame], 71, w));
        std::printf("    HUD fallback U+%04X: mixed/fallback %.3f, mixed/replacement %.3f\n", frame == 0 ? cp1 : cp2, agreement, replacement);
        AETHER_CHECK(main.size() > 35 && expected.size() > 20);
        AETHER_CHECK(shape(mixed[frame], 0, 71) == main);
        AETHER_CHECK(agreement > 0.83 && agreement > replacement + 0.20);
        AETHER_CHECK(shape(corrupt_primary[frame], 71, w) == expected);
    }
}

AETHER_TEST(Player_ShippingHudUsesLocalizedImageOnLiveLanguageSwitch) {
    const rhi::Backend backend = rhi::IsBackendAvailable(rhi::Backend::Vulkan) ? rhi::Backend::Vulkan : rhi::Backend::D3D12;
    if (!rhi::IsBackendAvailable(backend)) AETHER_SKIP("Vulkan and D3D12 are not built");

    const auto root = fs::temp_directory_path() / "aether_localized_hud_art" / assets::ToString(assets::NewAssetGuid());
    ProjectPaths paths;
    std::string error;
    if (!CreateProject(root, "LocalizedHud", &paths, &error)) { AETHER_CHECK(false); return; }
    fs::create_directories(paths.content / "UI");
    fs::create_directories(paths.content / "Scenes");
    fs::create_directories(paths.content / "fonts");
    fs::copy_file(fs::path(AETHER_REPO_ASSETS_DIR) / "fonts/Roboto-Medium.ttf", paths.content / "fonts/Roboto-Medium.ttf");

    const auto write_image = [&](const char* path, std::array<u8, 3> rgb) {
        std::vector<u8> pixels;
        for (u32 i = 0; i < 16; ++i) pixels.insert(pixels.end(), rgb.begin(), rgb.end());
        const auto png = assets::EncodePngRgb8(4, 4, pixels);
        std::ofstream out(paths.content / path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
        return !png.empty() && out.good();
    };
    if (!write_image("UI/logo.png", {255, 8, 8}) || !write_image("UI/logo.km-KH.png", {8, 255, 8}) ||
        !write_image("UI/plain.png", {8, 8, 255})) { AETHER_CHECK(false); return; }
    ui::Canvas hud;
    const auto image = [&](const char* path, f32 x) {
        auto* control = hud.Add<ui::Image>();
        control->brush.kind = ui::Brush::Kind::Image;
        control->brush.image = path;
        control->slot.position = {x, 16};
        control->slot.size = {32, 32};
    };
    image("UI/logo.png", 12);
    image("UI/plain.png", 56);
    std::ofstream(paths.content / "UI/Hud.aui") << ui::SaveLayout(hud);
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", {SceneEntity({
        {"WidgetComponent", {{"layout", "UI/Hud.aui"}, {"z", 0}, {"visible", true}}}})}}};
    std::ofstream(paths.content / "Scenes/Main.ascene") << scene.dump();
    ProjectSettings settings;
    if (!LoadProject(paths.file, settings, &error)) { AETHER_CHECK(false); return; }
    settings.startup_scene = "Scenes/Main.ascene";
    if (!SaveProject(paths.file, settings, &error)) { AETHER_CHECK(false); return; }
    cook::CookOptions options;
    options.project_file = paths.file;
    options.output_dir = root / "Shipping";
    options.configuration = cook::BuildConfiguration::Shipping;
    options.strict_validation = true;
    options.strip_source_textures = true;
    options.always_cook = {"UI/Hud.aui", "UI/logo.png", "UI/logo.km-KH.png", "UI/plain.png", "fonts/Roboto-Medium.ttf"};
    const auto cooked = cook::Cook(options);
    if (!cooked.ok) { AETHER_CHECK(false); return; }

    player::GamePackage package;
    if (!package.Mount(cooked.pak_file.string()) || !package.LoadManifest()) { AETHER_CHECK(false); return; }
    std::vector<u8> source;
    AETHER_CHECK(package.FindAsset("UI/logo.km-KH.png") != nullptr);
    AETHER_CHECK(!package.ReadContent("UI/logo.png", source) && !package.ReadContent("UI/logo.km-KH.png", source));
    player::Game game(package);
    if (!game.LoadStartupScene()) { AETHER_CHECK(false); return; }
    game.BeginPlay();
    game.Tick(1.0f / 60.0f);
    if (!game.Ui() || game.Ui()->LayerCount() != 1) { AETHER_CHECK(false); return; }
    game.Ui()->scale_settings.rule = ui::ScaleSettings::Rule::None;
    constexpr u32 w = 100, h = 64;
    auto device = rhi::CreateDevice(backend, false);
    auto target = device->CreateSwapChain(nullptr, w, h, 2);
    player::SceneRenderer renderer(*device, *target, package);
    auto cmd = device->CreateCommandList();
    const auto frame = [&](const char* language, u32 n) {
        game.Localization().SetLanguage(language);
        target->AcquireNextImage();
        cmd->Reset();
        renderer.Draw(game, *cmd, n % 2);
        cmd->Close();
        device->WaitForFence(device->Submit(*cmd, target.get()));
        std::vector<u8> pixels;
        AETHER_CHECK(target->ReadBack(pixels) && pixels.size() == w * h * 4);
        target->Present(false);
        return pixels;
    };
    const auto color = [](const std::vector<u8>& pixels, u32 x, u32 channel) {
        if (pixels.size() != w * h * 4) return false;
        for (u32 y = 24; y < 36; ++y) for (u32 sx = x; sx < x + 12; ++sx) {
            const u8* p = pixels.data() + (y * w + sx) * 4;
            if (p[channel] < 200 || p[(channel + 1) % 3] > 50 || p[(channel + 2) % 3] > 50) return false;
        }
        return true;
    };
    const auto english = frame("en", 0);
    const auto khmer = frame("km-KH-u-nu-latn", 1);
    const auto unsupported = frame("fr", 2);
    const auto english_again = frame("en", 3);
    AETHER_CHECK(color(english, 20, 0));
    AETHER_CHECK(color(khmer, 20, 1));
    AETHER_CHECK(color(unsupported, 20, 0));
    AETHER_CHECK(color(english_again, 20, 0));
    for (const auto* pixels : {&english, &khmer, &unsupported, &english_again}) AETHER_CHECK(color(*pixels, 64, 2));
}
