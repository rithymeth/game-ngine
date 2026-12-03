#pragma once

#include "world/scene_view.h"

#include <imgui.h>

#include <filesystem>
#include <string>

namespace aether::assets { class AssetDatabase; }

namespace aether::editor {

// Where a dragged asset would land in a 3D view: the ground (y = 0) under the mouse, rounded to `snap_step` when that is above zero, or the camera's target
// when the mouse looks along or away from the ground. The view is the rectangle at `origin` of `size`.
Vec3 DropPoint(const SceneViewCamera& camera, const ImVec2& origin, const ImVec2& size, const ImVec2& mouse, f32 snap_step);

// Puts a model (.gltf, .glb), prefab (.aprefab), tilemap (.atilemap), or sprite atlas (.aatlas) from the content folder into the scene at `at` (one undo step, selected),
// and says what happened in a line a view can show ("Placed ...", or why not). `placed` is set to whether anything was added. Prefabs, tilemaps, and atlases need `content_root`.
// For tilemaps, an optional same-project index avoids rescanning when its records still match the live files.
// With `parent` the new object goes under that entity (`at` relative to it) in the same single step: how a drop on a hierarchy row places it.
std::string PlaceContentAsset(SceneDocument& document, const std::filesystem::path& content_root, const std::string& content_path, const Vec3& at, bool* placed = nullptr,
                              Entity parent = kNullEntity, const assets::AssetDatabase* index = nullptr);

// The drop target both 3D views share (the Scene View and the Live Viewport): an asset dragged in from the Content Browser. While it is over the view a
// marker shows where it would land, and letting go places it.
struct ContentDrop {
    std::string note;      // the last thing there is to say (what was placed, or why not); empty before any drop
    bool preview = false;  // an asset is being dragged over the view
    Vec3 point{0.0f, 0.0f, 0.0f};

    // For the ImGui item just submitted over the view (an invisible button covering `origin`, `size`): accepts what the Content Browser drags onto it.
    void Accept(SceneDocument& document, const std::filesystem::path& content_root, const SceneViewCamera& camera, const ImVec2& origin, const ImVec2& size, f32 snap_step,
                const assets::AssetDatabase* index = nullptr);
    // The landing marker, when an asset is being dragged over the view.
    void DrawPreview(ImDrawList* draw, const SceneViewCamera& camera, const ImVec2& origin, const ImVec2& size) const;
};

} // namespace aether::editor
