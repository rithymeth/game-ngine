#include "aether/assets/gltf_loader.h"
#include "aether/assets/procedural_mesh.h"
#include "aether/assets/png_writer.h"
#include "aether/cook/cooker.h"
#include "aether/cook/mesh_cook.h"
#include "aether/gfx/rhi/command_list.h"
#include "aether/gfx/rhi/device.h"
#include "aether/player/game.h"
#include "aether/player/scene_renderer.h"
#include "aether/player/user_paths.h"
#include "aether/reflection/serialize.h"
#include "test_framework.h"
#include "../player/src/model_glb.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

using namespace aether;
using namespace aether::assets::procedural;
namespace fs = std::filesystem;
namespace rhi = aether::gfx::rhi;

// Virtual geometry, stage 4, through the whole renderer (docs/design/VIRTUAL_GEOMETRY.md): a lit sphere of 82,000 triangles, drawn the plain way and through the cluster
// path (AETHER_VIRTUAL_GEOMETRY=1) with the GPU choosing the clusters. At a cut of 0 pixels the clusters are the mesh and the picture must be the same; at 1 pixel the
// draw sends far fewer triangles and the picture is nearly the same; off, nothing changes.

namespace {

reflect::Json SceneEntity(reflect::Json components) { return {{"guid", assets::ToString(assets::NewAssetGuid())}, {"components", std::move(components)}}; }

reflect::Json TransformJson(std::initializer_list<f32> position, std::initializer_list<f32> rotation = {0, 0, 0, 1}, std::initializer_list<f32> scale = {1.0f, 1.0f, 1.0f}) {
    return {{"$v", 1}, {"position", position}, {"rotation", rotation}, {"scale", scale}};
}

void SetEnvironmentVariableForTest(const char* name, const char* value) {
#ifdef _WIN32
    _putenv_s(name, value);
#else
    if (*value != '\0') setenv(name, value, 1);
    else unsetenv(name);
#endif
}

// A sphere of 20 * 4^6 = 81,920 triangles and a radius of 1 m (times the scale asked), 9 m from the camera (which looks straight at it, down -Z) unless `z` moves it, lit
// by the sun and the sky.
fs::path CookSphereScene(const fs::path& root, std::initializer_list<f32> scale = {1.0f, 1.0f, 1.0f}, f32 z = 0.0f, f32 fov_degrees = 50.0f,
                         f32 ortho_height = 0.0f, f32 camera_z = 9.0f,
                         const assets::MeshPrimitiveData* indexed_mesh = nullptr, bool bake_clusters = false, bool normal_map = false, bool two_instances = false,
                         bool embed_normal_map = false, bool image_into_padding = false) {
    fs::create_directories(root / "Content/models");
    fs::create_directories(root / "Content/Scenes");
    const fs::path games = fs::path(AETHER_REPO_ASSETS_DIR).parent_path() / "games/AETHER-01";
    reflect::Json project = reflect::Json::parse(std::ifstream(games / "AETHER-01.aproject"));
    project["name"] = "ClusterScene";
    project["startup_scene"] = "Scenes/Main.ascene";
    project["always_cook"] = reflect::Json::array();
    std::ofstream(root / "ClusterScene.aproject") << project.dump(2);
    ProceduralMesh mesh;
    assets::MaterialData material;
    material.base_color = Vec4(0.7f, 0.45f, 0.3f, 1.0f);
    material.roughness = 0.5f;
    material.metallic = 0.0f;
    std::vector<u8> normal_png;
    if (normal_map) {
        material.normal_texture = "tilted_normal.png";
        std::vector<u8> pixels;
        for (int i = 0; i < 16; ++i) pixels.insert(pixels.end(), {128, 240, 188});
        normal_png = assets::EncodePngRgb8(4, 4, pixels);
        if (!embed_normal_map) {
            std::ofstream(root / "Content/models" / material.normal_texture, std::ios::binary)
                .write(reinterpret_cast<const char*>(normal_png.data()), static_cast<std::streamsize>(normal_png.size()));
        }
    }
    mesh.materials.push_back(material);
    if (indexed_mesh != nullptr) {
        mesh.mesh.primitives.push_back(*indexed_mesh);
    } else {
        MeshBuilder sphere;
        sphere.IcoSphere(6);
        mesh.mesh.primitives.push_back(sphere.Finish(Shading::Smooth, UvMode::Given, 0));
    }
    std::vector<u8> glb = EncodeGlb(mesh);
    if (normal_map && embed_normal_map) {
        std::string json;
        std::vector<u8> bin;
        const bool split = assets::ReadGlbChunks(glb, json, bin);
        AETHER_CHECK(split && !normal_png.empty());
        if (!split || normal_png.empty()) return {};
        auto doc = reflect::Json::parse(json);
        const usize view = doc["bufferViews"].size();
        const usize offset = bin.size(); // GLB BIN is already aligned to 4 bytes
        doc["bufferViews"].push_back({{"buffer", 0}, {"byteOffset", offset}, {"byteLength", normal_png.size()}});
        doc["images"][0] = {{"bufferView", view}, {"mimeType", "image/png"}};
        bin.insert(bin.end(), normal_png.begin(), normal_png.end());
        if (image_into_padding) {
            // Force alignment padding beyond the declared buffer. A decoder
            // that sees this whole PNG would accept the harmless trailing byte.
            if (bin.size() % 4 == 0) bin.push_back(0);
            doc["bufferViews"][view]["byteLength"] = bin.size() - offset + 1;
        }
        doc["buffers"][0]["byteLength"] = bin.size();
        glb = player::MakeGlb(doc.dump(), bin);
    }
    std::ofstream(root / "Content/models/ball.glb", std::ios::binary).write(reinterpret_cast<const char*>(glb.data()), static_cast<std::streamsize>(glb.size()));
    reflect::Json entities = {
        SceneEntity({{"Transform", TransformJson({0.0f, 0.0f, camera_z})},
                     {"Camera", {{"$v", 1}, {"projection", ortho_height > 0.0f ? "Orthographic" : "Perspective"}, {"fov_degrees", fov_degrees}, {"near_plane", 0.1f}, {"far_plane", 100.0f}, {"ortho_height", ortho_height}, {"priority", 0}}}}),
        SceneEntity({{"Transform", TransformJson({0, 0, 0}, {-0.26f, 0.9f, 0.1f, 0.34f})},
                     {"DirectionalLight", {{"$v", 1}, {"color", {1.0f, 0.95f, 0.88f}}, {"intensity", 3.0f}, {"cast_shadows", false}}}}),
        SceneEntity({{"Transform", TransformJson({0, 0, 0})},
                     {"SkyLight", {{"$v", 1}, {"color", {1.0f, 1.0f, 1.0f}}, {"intensity", 1.0f}, {"environment", ""}, {"environment_rotation_degrees", 0.0f}}}}),
        SceneEntity({{"Transform", TransformJson({two_instances ? -2.0f : 0.0f, 0, z}, {0, 0, 0, 1}, scale)}, {"ModelRenderer", {{"$v", 1}, {"model", ""}, {"asset_path", "models/ball.glb"}}}})};
    if (two_instances) {
        entities.push_back(SceneEntity({{"Transform", TransformJson({2, 0, z - 4}, {0, 0, 0, 1}, {0.65f, 0.65f, 0.65f})},
                                        {"ModelRenderer", {{"$v", 1}, {"model", ""}, {"asset_path", "models/ball.glb"}}}}));
    }
    const reflect::Json scene = {{"$type", "Scene"}, {"$version", 1}, {"entities", entities}};
    std::ofstream(root / "Content/Scenes/Main.ascene") << scene.dump(2);
    cook::CookOptions options;
    options.project_file = root / "ClusterScene.aproject";
    options.output_dir = root / "cooked";
    options.cook_clusters = bake_clusters;
    const auto cooked = cook::Cook(options);
    AETHER_CHECK(cooked.ok);
    return cooked.ok ? cooked.pak_file : fs::path();
}

struct Frame {
    std::vector<u8> pixels;
    player::SceneRenderer::VirtualGeometryStats stats;
    bool device_ready = false;
    bool supported = false; // the device could draw through clusters
    double first_draw_ms = 0.0; // CPU recording, including first-use model loading
};

// The scene drawn a few frames (the renderer's own resources settle in the first), the last one read, with the environment as the caller set it.
Frame Render(const fs::path& root, const fs::path& pak_file, u32 width, u32 height, const fs::path& patch = {}) {
    Frame frame;
    std::unique_ptr<rhi::IDevice> device;
    try {
        device = rhi::CreateDevice(rhi::Backend::Vulkan, false);
    } catch (const std::exception&) {
    }
    if (!device) return frame;
    frame.device_ready = true;
    frame.supported = device->SupportsIndirectDraw() && device->SupportsIndirectCount() && device->SupportsStorageBufferRead();
    player::GamePackage package;
    std::string error;
    const bool mounted = package.Mount(pak_file.string(), 0, &error) &&
                         (patch.empty() || package.Mount(patch.string(), 1, &error)) && package.LoadManifest(&error);
    AETHER_CHECK(mounted);
    if (!mounted) return frame;
    player::Game game(package);
    game.SetUserPaths(player::ResolveUserPaths("ClusterScene", root / "user"));
    AETHER_CHECK(game.LoadStartupScene(&error));
    game.BeginPlay();
    game.Tick(1.0f / 60.0f);
    std::unique_ptr<rhi::ISwapChain> target = device->CreateSwapChain(nullptr, width, height, 2);
    {
        player::SceneRenderer renderer(*device, *target, package);
        std::unique_ptr<rhi::ICommandList> cmd = device->CreateCommandList();
        for (u32 index = 0; index < 5; ++index) {
            target->AcquireNextImage();
            cmd->Reset();
            const auto start = std::chrono::steady_clock::now();
            renderer.Draw(game, *cmd, index % 2);
            if (index == 0) frame.first_draw_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
            cmd->Close();
            device->WaitForFence(device->Submit(*cmd, target.get()));
            if (index == 4) {
                AETHER_CHECK(target->ReadBack(frame.pixels) && frame.pixels.size() == static_cast<usize>(width) * height * 4);
                frame.stats = renderer.VirtualGeometry();
            }
            target->Present(false);
        }
    }
    return frame;
}

// The mean over the pixels of the largest channel difference, and how many pixels differ at all.
struct Difference {
    double mean = 0.0;
    usize differing = 0;
};
Difference Compare(const std::vector<u8>& a, const std::vector<u8>& b) {
    Difference d;
    if (a.size() != b.size() || a.empty()) {
        d.mean = 1e9;
        return d;
    }
    double total = 0.0;
    for (usize i = 0; i < a.size(); i += 4) {
        int worst = 0;
        for (usize c = 0; c < 3; ++c) worst = std::max(worst, std::abs(static_cast<int>(a[i + c]) - static_cast<int>(b[i + c])));
        total += worst;
        d.differing += worst != 0 ? 1 : 0;
    }
    d.mean = total / static_cast<double>(a.size() / 4);
    return d;
}

constexpr u32 kW = 640, kH = 360;
constexpr u64 kSphereTriangles = 81920;

} // namespace

AETHER_TEST(VirtualGeometryPlayer_OffByDefaultAndTheDrawIsTheMeshAtZeroPixels) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0"); // no sub-pixel jitter between frames: what differs is the clusters
    const fs::path root = fs::temp_directory_path() / "aether_vg_scene" / assets::ToString(assets::NewAssetGuid());
    const fs::path pak = CookSphereScene(root);
    if (pak.empty()) return;

    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame plain = Render(root, pak, kW, kH);
    if (!plain.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (plain.pixels.empty()) return;
    AETHER_CHECK(!plain.stats.enabled && plain.stats.primitives == 0 && plain.stats.draws == 0);

    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0");
    const Frame exact = Render(root, pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");
    if (!exact.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (!exact.supported) AETHER_SKIP("Vulkan device lacks cluster draw prerequisites");
    AETHER_CHECK(exact.stats.enabled && exact.stats.primitives == 1 && exact.stats.draws == 1);
    // Every triangle the camera can see is drawn once (the back half is culled by the cull on the GPU, the rest is the mesh): the picture is the plain one.
    AETHER_CHECK(exact.stats.triangles_full == kSphereTriangles && exact.stats.triangles_drawn > 0 && exact.stats.triangles_drawn <= kSphereTriangles);
    const Difference same = Compare(plain.pixels, exact.pixels);
    AETHER_CHECK(same.differing == 0);
}

AETHER_TEST(VirtualGeometryPlayer_OnePixelDrawsFarFewerTrianglesAndTheSamePicture) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_scene" / assets::ToString(assets::NewAssetGuid());
    const fs::path pak = CookSphereScene(root);
    if (pak.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame plain = Render(root, pak, kW, kH);
    if (!plain.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (plain.pixels.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame cut = Render(root, pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");
    if (!cut.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (!cut.supported) AETHER_SKIP("Vulkan device lacks cluster draw prerequisites");
    AETHER_CHECK(cut.stats.draws == 1 && cut.stats.triangles_full == kSphereTriangles);
    // The sphere is about 190 pixels across: at a pixel of error most of its 82,000 triangles are smaller than the picture can tell apart.
    AETHER_CHECK(cut.stats.triangles_drawn > 0 && cut.stats.triangles_drawn < kSphereTriangles / 4);
    const Difference near = Compare(plain.pixels, cut.pixels);
    AETHER_CHECK(near.mean < 0.5);
}

AETHER_TEST(VirtualGeometryPlayer_ASmallerModelIsCutHarderBecauseItCoversFewerPixels) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_scene" / assets::ToString(assets::NewAssetGuid());
    const fs::path big_pak = CookSphereScene(root / "big", {2.0f, 2.0f, 2.0f});
    const fs::path small_pak = CookSphereScene(root / "small", {0.5f, 0.5f, 0.5f});
    if (big_pak.empty() || small_pak.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame big = Render(root / "big", big_pak, kW, kH);
    const Frame small = Render(root / "small", small_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");
    if (!big.device_ready || !small.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (!big.supported || !small.supported) AETHER_SKIP("Vulkan device lacks cluster draw prerequisites");
    if (big.pixels.empty() || small.pixels.empty()) return;
    AETHER_CHECK(big.stats.draws == 1 && small.stats.draws == 1);
    // Four times the size is sixteen times the pixels: the one is cut where the other is not, whatever the scale did to the mesh's own sizes.
    AETHER_CHECK(small.stats.triangles_drawn > 0 && small.stats.triangles_drawn < big.stats.triangles_drawn);
}

AETHER_TEST(VirtualGeometryPlayer_WhatItCannotCutRightIsDrawnWhole) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_scene" / assets::ToString(assets::NewAssetGuid());
    const fs::path stretched_pak = CookSphereScene(root / "stretched", {1.0f, 2.0f, 1.0f}); // an unequal scale: its pixel error is not one number
    const fs::path behind_pak = CookSphereScene(root / "behind", {1.0f, 1.0f, 1.0f}, 30.0f); // behind the camera
    if (stretched_pak.empty() || behind_pak.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame plain = Render(root / "stretched", stretched_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame stretched = Render(root / "stretched", stretched_pak, kW, kH);
    const Frame behind = Render(root / "behind", behind_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");
    if (!plain.device_ready || !stretched.device_ready || !behind.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (!stretched.supported || !behind.supported) AETHER_SKIP("Vulkan device lacks cluster draw prerequisites");
    if (plain.pixels.empty() || stretched.pixels.empty() || behind.pixels.empty()) return;
    AETHER_CHECK(stretched.stats.primitives == 1 && stretched.stats.draws == 0); // it has clusters, and this draw does not use them
    AETHER_CHECK(Compare(plain.pixels, stretched.pixels).differing == 0);        // so it is drawn as before
    AETHER_CHECK(behind.stats.draws == 0 && behind.stats.frames == 0);           // nothing the camera sees: no cull is made at all
}

AETHER_TEST(VirtualGeometryPlayer_ClustersOutsideTheViewAreLeftOut) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_scene" / assets::ToString(assets::NewAssetGuid());
    // The same sphere (4 m in radius, 7 m from the lens) seen through a lens that crops it top and bottom, and through one wide enough to hold all of it. The back-facing
    // clusters go the same way in both (the camera is where it is); what is left out of the first is what is outside its picture.
    const fs::path cropped_pak = CookSphereScene(root / "cropped", {4.0f, 4.0f, 4.0f}, 2.0f, 50.0f);
    const fs::path whole_pak = CookSphereScene(root / "whole", {4.0f, 4.0f, 4.0f}, 2.0f, 110.0f);
    if (cropped_pak.empty() || whole_pak.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0"); // the finest cut: every cluster that can be seen, and only those
    const Frame cropped = Render(root / "cropped", cropped_pak, kW, kH);
    const Frame whole = Render(root / "whole", whole_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");
    if (!whole.device_ready || !cropped.device_ready) AETHER_SKIP("could not create a Vulkan device");
    if (!whole.supported || !cropped.supported) AETHER_SKIP("Vulkan device lacks cluster draw prerequisites");
    if (whole.pixels.empty() || cropped.pixels.empty()) return;
    AETHER_CHECK(whole.stats.draws == 1 && cropped.stats.draws == 1);
    AETHER_CHECK(cropped.stats.triangles_drawn > 0 && cropped.stats.triangles_drawn < whole.stats.triangles_drawn * 9 / 10);
}

AETHER_TEST(VirtualGeometryPlayer_OrthographicCutIsStableWhenTheCameraDollies) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_scene" / assets::ToString(assets::NewAssetGuid());
    const fs::path near_pak = CookSphereScene(root / "near", {1, 1, 1}, 0.0f, 50.0f, 4.0f, 3.0f);
    const fs::path far_pak = CookSphereScene(root / "far", {1, 1, 1}, 0.0f, 50.0f, 4.0f, 80.0f);
    if (near_pak.empty() || far_pak.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame plain = Render(root / "near", near_pak, kW, kH);
    if (!plain.device_ready) AETHER_SKIP("could not create a Vulkan device");
    AETHER_CHECK(!plain.pixels.empty());
    if (plain.pixels.empty()) return;
    if (!plain.supported) AETHER_SKIP("Vulkan device lacks indirect-count draws or storage buffer readback");

    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0");
    const Frame exact = Render(root / "near", near_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame near = Render(root / "near", near_pak, kW, kH);
    const Frame far = Render(root / "far", far_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");

    AETHER_CHECK(exact.stats.draws == 1 && exact.stats.triangles_drawn == kSphereTriangles);
    AETHER_CHECK(!exact.pixels.empty() && Compare(plain.pixels, exact.pixels).differing == 0);
    AETHER_CHECK(near.stats.draws == 1 && far.stats.draws == 1);
    AETHER_CHECK(near.stats.triangles_drawn > 0 && near.stats.triangles_drawn < kSphereTriangles);
    const Difference at_one_pixel = Compare(plain.pixels, near.pixels);
    std::printf("    Orthographic cut: %llu / %llu triangles at 3 m, %llu at 80 m; mean pixel difference %.4f / 255\n",
                static_cast<unsigned long long>(near.stats.triangles_drawn), static_cast<unsigned long long>(near.stats.triangles_full),
                static_cast<unsigned long long>(far.stats.triangles_drawn), at_one_pixel.mean);
    AETHER_CHECK(near.stats.triangles_drawn == far.stats.triangles_drawn);
    AETHER_CHECK(at_one_pixel.mean < 0.5);
}

AETHER_TEST(VirtualGeometryPlayer_UsesMatchingBakedClustersAndFallsBack) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_baked" / assets::ToString(assets::NewAssetGuid());
    // An indexed, slightly curved grid; unlike the split-vertex sphere, this
    // has connected source triangles and a useful multilevel offline cut.
    constexpr u32 side = 33;
    constexpr u32 tris = (side - 1) * (side - 1) * 2;
    assets::MeshPrimitiveData grid;
    grid.material = 0;
    for (u32 y = 0; y < side; ++y) {
        for (u32 x = 0; x < side; ++x) {
            const f32 px = (static_cast<f32>(x) / (side - 1) - 0.5f) * 4.0f;
            const f32 py = (static_cast<f32>(y) / (side - 1) - 0.5f) * 4.0f;
            const f32 z = (px * px + py * py) * 0.03f;
            grid.vertices.push_back({{px, py, z}, {0, 0, 1}, {px, py}, {1, 0, 0, 1}});
            if (x + 1 < side && y + 1 < side) {
                const u32 a = y * side + x;
                grid.indices.insert(grid.indices.end(), {a, a + 1, a + side, a + 1, a + side + 1, a + side});
            }
        }
    }
    const fs::path baked_pak = CookSphereScene(root / "baked", {1, 1, 1}, 0, 50, 6, 9, &grid, true);
    const fs::path unbaked_pak = CookSphereScene(root / "unbaked", {1, 1, 1}, 0, 50, 6, 9, &grid);
    if (baked_pak.empty() || unbaked_pak.empty()) return;

    pak::PakReader reader;
    const bool opened = reader.Open(baked_pak.string());
    AETHER_CHECK(opened);
    if (!opened) return;
    const auto entry = std::find_if(reader.Entries().begin(), reader.Entries().end(), [](const pak::PakEntry& e) {
        return e.path.starts_with("Cooked/") && e.path.ends_with(".amesh");
    });
    AETHER_CHECK(entry != reader.Entries().end());
    if (entry == reader.Entries().end()) return;
    std::vector<u8> payload;
    cook::CookedMesh stale;
    const bool loaded = reader.Read(entry->path, payload) && cook::LoadAmesh(payload, stale);
    AETHER_CHECK(loaded && stale.primitives.size() == 1);
    if (!loaded || stale.primitives.size() != 1) return;
    auto& prim = stale.primitives.front();
    AETHER_CHECK(prim.clusters.level_count > 1 && !prim.vertices.empty());
    if (prim.vertices.empty()) return;
    prim.vertices[0].uv[0] += 0.25f; // valid archive and hierarchy, wrong vertex stream
    const fs::path mismatch = root / "mismatch.apak";
    const fs::path corrupt = root / "corrupt.apak";
    pak::PakWriter stale_writer, corrupt_writer;
    AETHER_CHECK(stale_writer.Add(entry->path, cook::SaveAmesh(stale)) && stale_writer.Write(mismatch.string()));
    payload[0] ^= 0xff; // valid patch archive around unreadable cooked mesh bytes
    AETHER_CHECK(corrupt_writer.Add(entry->path, payload) && corrupt_writer.Write(corrupt.string()));

    constexpr u32 w = 320, h = 180;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame direct = Render(root, baked_pak, w, h);
    if (!direct.device_ready) AETHER_SKIP("could not create a Vulkan device");
    AETHER_CHECK(!direct.pixels.empty() && direct.stats.primitives == 0);
    if (direct.pixels.empty()) return;
    if (!direct.supported) AETHER_SKIP("Vulkan device lacks indirect-count draws or storage buffer readback");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_MIN_TRIANGLES", "1000");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0");
    const Frame exact = Render(root, baked_pak, w, h);
    const Frame stale_fallback = Render(root, baked_pak, w, h, mismatch);
    const Frame corrupt_fallback = Render(root, baked_pak, w, h, corrupt);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame coarse = Render(root, baked_pak, w, h);
    const Frame rebuilt = Render(root, unbaked_pak, w, h);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_MIN_TRIANGLES", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");

    AETHER_CHECK(exact.stats.baked_primitives == 1 && exact.stats.draws == 1 && exact.stats.triangles_drawn == tris);
    AETHER_CHECK(Compare(direct.pixels, exact.pixels).differing == 0);
    for (const Frame* fallback : {&stale_fallback, &corrupt_fallback}) {
        AETHER_CHECK(fallback->stats.baked_primitives == 0 && fallback->stats.draws == 1);
        AETHER_CHECK(Compare(direct.pixels, fallback->pixels).differing == 0);
    }
    AETHER_CHECK(coarse.stats.baked_primitives == 1 && rebuilt.stats.baked_primitives == 0);
    AETHER_CHECK(coarse.stats.draws == 1 && rebuilt.stats.draws == 1);
    AETHER_CHECK(coarse.stats.triangles_drawn > 0 && coarse.stats.triangles_drawn < tris);
    AETHER_CHECK(coarse.stats.triangles_drawn == rebuilt.stats.triangles_drawn);
    AETHER_CHECK(Compare(coarse.pixels, rebuilt.pixels).differing == 0);
}

AETHER_TEST(VirtualGeometryPlayer_UsesBakedClustersOnDenseSplitVertexMesh) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_dense_baked" / assets::ToString(assets::NewAssetGuid());
    const auto baked_pak = CookSphereScene(root / "baked", {1, 1, 1}, 0, 50, 0, 9, nullptr, true);
    const auto plain_pak = CookSphereScene(root / "unbaked");
    if (baked_pak.empty() || plain_pak.empty()) return;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame direct = Render(root, plain_pak, kW, kH);
    if (!direct.device_ready) AETHER_SKIP("could not create a Vulkan device");
    AETHER_CHECK(!direct.pixels.empty());
    if (direct.pixels.empty()) return;
    if (!direct.supported) AETHER_SKIP("Vulkan device lacks indirect-count draws or storage buffer readback");

    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0");
    const Frame exact = Render(root, baked_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame baked = Render(root, baked_pak, kW, kH);
    const Frame rebuilt = Render(root, plain_pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");

    AETHER_CHECK(exact.stats.baked_primitives == 1 && exact.stats.draws == 1);
    AETHER_CHECK(Compare(direct.pixels, exact.pixels).differing == 0);
    AETHER_CHECK(baked.stats.baked_primitives == 1 && rebuilt.stats.baked_primitives == 0);
    AETHER_CHECK(baked.stats.draws == 1 && rebuilt.stats.draws == 1);
    AETHER_CHECK(baked.stats.triangles_full == kSphereTriangles);
    AETHER_CHECK(baked.stats.triangles_drawn > 0 && baked.stats.triangles_drawn < kSphereTriangles / 4);
    AETHER_CHECK(baked.stats.triangles_drawn == rebuilt.stats.triangles_drawn);
    AETHER_CHECK(Compare(baked.pixels, rebuilt.pixels).differing == 0);
    std::printf("    Dense split sphere: %llu / %llu triangles; first CPU draw %.1f ms baked, %.1f ms rebuilt (one sample each)\n",
                static_cast<unsigned long long>(baked.stats.triangles_drawn), static_cast<unsigned long long>(baked.stats.triangles_full),
                baked.first_draw_ms, rebuilt.first_draw_ms);
}

AETHER_TEST(VirtualGeometryPlayer_FullDetailPreservesNormalMappedCornerShading) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_tangents" / assets::ToString(assets::NewAssetGuid());
    assets::MeshPrimitiveData split;
    split.material = 0;
    constexpr u32 n = 24;
    for (u32 y = 0; y < n; ++y) {
        for (u32 x = 0; x < n; ++x) {
            // Each corner has the same position/normal/UV as its neighbours,
            // but the two triangles use opposite tangent handedness.
            const u32 dx[6] = {0, 1, 0, 1, 1, 0};
            const u32 dy[6] = {0, 0, 1, 0, 1, 1};
            for (u32 c = 0; c < 6; ++c) {
                const f32 u = static_cast<f32>(x + dx[c]) / n, v = static_cast<f32>(y + dy[c]) / n;
                split.indices.push_back(static_cast<u32>(split.vertices.size()));
                split.vertices.push_back({{(u - 0.5f) * 4, (v - 0.5f) * 4, 0}, {0, 0, 1}, {u, v}, {1, 0, 0, c < 3 ? 1.0f : -1.0f}});
            }
        }
    }
    // The baked model embeds the normal map in its BIN chunk; the rebuilt
    // model reads the same PNG as a separate packaged asset.
    const auto baked_pak = CookSphereScene(root / "baked", {1, 1, 1}, 0, 50, 6, 9, &split, true, true, false, true);
    const auto rebuilt_pak = CookSphereScene(root / "rebuilt", {1, 1, 1}, 0, 50, 6, 9, &split, false, true);
    const auto flat_pak = CookSphereScene(root / "flat", {1, 1, 1}, 0, 50, 6, 9, &split, false, false);
    const auto padded_pak = CookSphereScene(root / "padded", {1, 1, 1}, 0, 50, 6, 9, &split, false, true, false, true, true);
    if (baked_pak.empty() || rebuilt_pak.empty() || flat_pak.empty() || padded_pak.empty()) return;

    // Emulate an older bake that changed one leaf corner to a position/
    // normal/UV duplicate with the opposite handedness. The file, counts
    // and original source vertex/index streams all remain valid.
    pak::PakReader reader;
    const bool opened = reader.Open(baked_pak.string());
    AETHER_CHECK(opened);
    if (!opened) return;
    const auto entry = std::find_if(reader.Entries().begin(), reader.Entries().end(), [](const pak::PakEntry& e) {
        return e.path.starts_with("Cooked/") && e.path.ends_with(".amesh");
    });
    AETHER_CHECK(entry != reader.Entries().end());
    if (entry == reader.Entries().end()) return;
    std::vector<u8> bytes;
    cook::CookedMesh old;
    const bool decoded = reader.Read(entry->path, bytes) && cook::LoadAmesh(bytes, old);
    AETHER_CHECK(decoded && old.primitives.size() == 1);
    if (!decoded || old.primitives.size() != 1) return;
    auto& hierarchy = old.primitives.front().clusters;
    const auto leaf_end = hierarchy.indices.begin() + hierarchy.leaf_triangles() * 3;
    const auto corner = std::find(hierarchy.indices.begin(), leaf_end, 1u);
    AETHER_CHECK(corner != leaf_end);
    if (corner == leaf_end) return;
    *corner = 3; // same geometric vertex in the second triangle
    const fs::path patch = root / "old-bake.apak";
    pak::PakWriter writer;
    const bool written = writer.Add(entry->path, cook::SaveAmesh(old)) && writer.Write(patch.string());
    AETHER_CHECK(written);
    if (!written) return;

    constexpr u32 w = 320, h = 180;
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame direct = Render(root, baked_pak, w, h);
    if (!direct.device_ready) AETHER_SKIP("could not create a Vulkan device");
    const Frame flat = Render(root, flat_pak, w, h);
    const Frame padded = Render(root, padded_pak, w, h);
    const bool read_pixels = !direct.pixels.empty() && !flat.pixels.empty() && !padded.pixels.empty();
    AETHER_CHECK(read_pixels);
    if (!read_pixels) return;
    AETHER_CHECK(Compare(flat.pixels, padded.pixels).differing == 0);
    if (!direct.supported) AETHER_SKIP("Vulkan device lacks indirect-count draws or storage buffer readback");
    AETHER_CHECK(Compare(direct.pixels, flat.pixels).differing > 100); // confirm the normal map actually affects the render
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_MIN_TRIANGLES", "1000");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0");
    const Frame baked = Render(root, baked_pak, w, h);
    const Frame rebuilt = Render(root, rebuilt_pak, w, h);
    const Frame older = Render(root, baked_pak, w, h, patch);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_MIN_TRIANGLES", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");
    AETHER_CHECK(baked.stats.baked_primitives == 1 && rebuilt.stats.baked_primitives == 0);
    AETHER_CHECK(baked.stats.draws == 1 && rebuilt.stats.draws == 1);
    AETHER_CHECK(baked.stats.triangles_drawn == split.indices.size() / 3 && rebuilt.stats.triangles_drawn == baked.stats.triangles_drawn);
    AETHER_CHECK(Compare(direct.pixels, baked.pixels).differing == 0);
    AETHER_CHECK(Compare(direct.pixels, rebuilt.pixels).differing == 0);
    AETHER_CHECK(older.stats.baked_primitives == 0 && older.stats.draws == 1);
    AETHER_CHECK(Compare(direct.pixels, older.pixels).differing == 0);
}

AETHER_TEST(VirtualGeometryPlayer_TwoInstancesKeepTheirOwnDrawsWithSharedCulling) {
    if (!rhi::IsBackendAvailable(rhi::Backend::Vulkan)) AETHER_SKIP("Vulkan is not built");
    SetEnvironmentVariableForTest("AETHER_RENDER_TAA", "0");
    const fs::path root = fs::temp_directory_path() / "aether_vg_instances" / assets::ToString(assets::NewAssetGuid());
    const auto pak = CookSphereScene(root, {1, 1, 1}, 0, 50, 0, 9, nullptr, true, false, true);
    if (pak.empty()) return;

    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    const Frame direct = Render(root, pak, kW, kH);
    if (!direct.device_ready) AETHER_SKIP("could not create a Vulkan device");
    AETHER_CHECK(!direct.pixels.empty());
    if (direct.pixels.empty()) return;
    if (!direct.supported) AETHER_SKIP("Vulkan device lacks indirect-count draws or storage buffer readback");

    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "1");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "0");
    const Frame exact = Render(root, pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "1");
    const Frame coarse = Render(root, pak, kW, kH);
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY", "");
    SetEnvironmentVariableForTest("AETHER_VIRTUAL_GEOMETRY_PIXELS", "");

    AETHER_CHECK(exact.stats.primitives == 1 && exact.stats.baked_primitives == 1 && exact.stats.draws == 2);
    AETHER_CHECK(exact.stats.frames == 5 && exact.stats.triangles_full == 2 * kSphereTriangles);
    AETHER_CHECK(Compare(direct.pixels, exact.pixels).differing == 0);
    AETHER_CHECK(coarse.stats.draws == 2 && coarse.stats.triangles_full == 2 * kSphereTriangles);
    AETHER_CHECK(coarse.stats.triangles_drawn > 0 && coarse.stats.triangles_drawn < exact.stats.triangles_drawn / 2);
    AETHER_CHECK(Compare(direct.pixels, coarse.pixels).mean < 0.5);
}
