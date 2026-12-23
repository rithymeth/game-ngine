#include "tilemap_tools.h"

#include "image_util.h"
#include "project_host.h"

#include "aether/assets/image.h"
#include "aether/assets/tilemap_format.h"
#include "aether/assets/tileset_format.h"
#include "aether/sprite2d/tilemap.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <fstream>
#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <utility>

namespace aether::mcp {

namespace {

using namespace detail;
namespace sp = aether::sprite2d;

// Allow a full-size layer without multiplying the format limit by the layer count.
constexpr u32 kMaxAuthoringCells = assets::kMaxTilemapCells;
constexpr u32 kMaxAuthoringLayers = 16;
constexpr i32 kMaxPaintTile = 1000000;
constexpr i32 kTextAutotileLimit = 10000;
constexpr const char* kSymbols = "0123456789abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ";
constexpr const char* kAutotileSymbols = "~=+*%@&$^";

u32 RequireTilemapDimension(const Json& value, std::string_view label) {
    if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<i64>() < 1) ||
        value.get<u64>() == 0 || value.get<u64>() > assets::kMaxTilemapCells)
        throw ToolError(std::string(label) + " must be an integer from 1 to " +
                        std::to_string(assets::kMaxTilemapCells));
    return value.get<u32>();
}

void RequireTilemapSize(u32 width, u32 height, usize layers, std::string_view context = {}) {
    const u64 area = static_cast<u64>(width) * height;
    if (area > assets::kMaxTilemapCells)
        throw ToolError(std::string(context) + "a layer would exceed the tilemap format limit of " +
                        std::to_string(assets::kMaxTilemapCells) + " cells");
    if (area != 0 && layers > kMaxAuthoringCells / area)
        throw ToolError(std::string(context) + "the map would exceed the authoring budget of " +
                        std::to_string(kMaxAuthoringCells) + " cells across all layers");
}

void RequireSolidTileId(u64 tile) {
    if (tile >= assets::kTilesetSolidIdLimit)
        throw ToolError("solid tile index " + std::to_string(tile) + " exceeds the tileset format limit");
}

std::string WithExtension(std::string rel, const char* ext) {
    if (rel.empty()) throw ToolError("\"path\" must name a file under Content/");
    if (fs::path(rel).extension() != ext) rel += ext;
    return rel;
}

// The asset a tool names, which must be of the given importer.
const AssetRecord& RequireOfType(OpenProject& p, const Json& args, const char* key, const char* importer) {
    const AssetRecord& r = FindAsset(p, RequireString(args, key));
    if (r.importer != importer) throw ToolError(r.path + " is not a " + importer + " (it is a " + r.importer + ")");
    return r;
}

sp::Tileset LoadTilesetAsset(OpenProject& p, const AssetRecord& r) {
    sp::Tileset t;
    std::string error;
    if (!sp::LoadTileset(p.database->SourcePath(r.guid), t, &error)) throw ToolError("Could not read " + r.path + ": " + error);
    return t;
}

sp::TilemapData LoadTilemapAsset(OpenProject& p, const AssetRecord& r) {
    sp::TilemapData m;
    std::string error;
    if (!sp::LoadTilemap(p.database->SourcePath(r.guid), m, &error)) throw ToolError("Could not read " + r.path + ": " + error);
    return m;
}

struct TileRegion {
    i32 x, y, width, height;

    Json ToJson() const { return {{"x", x}, {"y", y}, {"width", width}, {"height", height}}; }
};

Json TileRegionSchema() {
    return Schema({{"x", {{"type", "integer"}, {"minimum", 0}, {"description", "Leftmost tile column"}}},
                   {"y", {{"type", "integer"}, {"minimum", 0}, {"description", "Bottom tile row (row 0 is the bottom of the map)"}}},
                   {"width", {{"type", "integer"}, {"minimum", 1}}},
                   {"height", {{"type", "integer"}, {"minimum", 1}}}}, {"x", "y", "width", "height"});
}

TileRegion RequestedTileRegion(const sp::TilemapData& map, const Json& args) {
    if (!args.contains("region")) return {0, 0, static_cast<i32>(map.width), static_cast<i32>(map.height)};
    if (map.width == 0 || map.height == 0) throw ToolError("The map has no size");
    const auto& region = args["region"];
    if (!region.is_object()) throw ToolError("\"region\" must specify x, y, width and height in tile coordinates");
    const auto field = [&](const char* name, u32 max, bool positive) -> i32 {
        const auto it = region.find(name);
        if (it == region.end() || !it->is_number_integer() ||
            (!it->is_number_unsigned() && it->get<i64>() < 0) ||
            it->get<u64>() > max || (positive && it->get<u64>() == 0))
            throw ToolError(std::string("region.") + name + " must be an integer from " +
                            (positive ? "1" : "0") + " to " + std::to_string(max));
        return it->get<i32>();
    };
    const i32 x = field("x", map.width - 1, false);
    const i32 y = field("y", map.height - 1, false);
    return {x, y, field("width", map.width - static_cast<u32>(x), true),
                  field("height", map.height - static_cast<u32>(y), true)};
}

void SaveWithScan(OpenProject& p, const std::string& rel, const std::function<bool(const fs::path&, std::string*)>& save) {
    const fs::path file = ContentFile(p, rel);
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::string error;
    if (!save(file, &error)) throw ToolError("Could not write " + rel + ": " + error);
    p.database->Scan();
}

// Keep the compact text form for ordinary autotiles; larger rule indices
// must use the object form accepted by ParseCell.
Json CellJson(i32 cell) {
    if (!sp::IsAutotileCell(cell)) return cell;
    const usize rule = sp::AutotileIndex(cell);
    if (rule < kTextAutotileLimit) return "autotile:" + std::to_string(rule);
    return {{"autotile", rule}};
}

i32 ParseCell(const Json& j, const std::string& what) {
    if (j.is_number_unsigned()) {
        if (j.get<u64>() <= static_cast<u64>(kMaxPaintTile)) return j.get<i32>();
    } else if (j.is_number_integer()) {
        const i64 v = j.get<i64>();
        if (v >= -1 && v <= kMaxPaintTile) return static_cast<i32>(v);
    } else if (j.is_string()) {
        const std::string s = j.get<std::string>();
        if (s == "empty" || s == ".") return sp::kEmpty;
        if (s.rfind("autotile:", 0) == 0) {
            try {
                const std::string suffix = s.substr(9);
                usize consumed = 0;
                const int n = std::stoi(suffix, &consumed);
                if (consumed == suffix.size() && n >= 0 && n < kTextAutotileLimit) return sp::AutotileCell(static_cast<usize>(n));
            } catch (...) {}
        }
    } else if (j.is_object() && j.contains("autotile")) {
        const auto& rule = j["autotile"];
        // The encoded cell kAutotileBase - index must fit in a signed i32.
        constexpr u64 max_index = static_cast<i64>(sp::kAutotileBase) - std::numeric_limits<i32>::min();
        if (rule.is_number_integer() && (rule.is_number_unsigned() || rule.get<i64>() >= 0) &&
            rule.get<u64>() <= max_index)
            return sp::AutotileCell(static_cast<usize>(rule.get<u64>()));
    }
    throw ToolError(what + " must be a tile number (0 or more), -1 for empty, or \"autotile:N\"");
}

usize LayerIndex(const sp::TilemapData& m, const Json& args) {
    if (!args.contains("layer")) {
        if (m.layers.empty()) throw ToolError("The tilemap has no layers (add one with the add_layer operation)");
        return 0;
    }
    if (args["layer"].is_string()) {
        const auto& name = args["layer"].get_ref<const std::string&>();
        std::optional<usize> first;
        std::string indices;
        for (usize i = 0; i < m.layers.size(); ++i) {
            if (m.layers[i].name != name) continue;
            if (!first) {
                first = i;
                continue;
            }
            if (indices.empty()) indices = std::to_string(*first);
            indices += ", " + std::to_string(i);
        }
        if (!indices.empty())
            throw ToolError("Layer name \"" + name + "\" is ambiguous (indices: " + indices +
                            "); use a zero-based layer index");
        if (first) return *first;
        throw ToolError("No layer named \"" + name + "\"");
    }
    if (args["layer"].is_number_integer() && args["layer"].get<long long>() >= 0 && args["layer"].get<usize>() < m.layers.size()) return args["layer"].get<usize>();
    throw ToolError("\"layer\" must be a layer name or a valid index");
}

std::string CellName(i32 cell) { return cell == sp::kEmpty ? "empty" : (sp::IsAutotileCell(cell) ? "autotile:" + std::to_string(sp::AutotileIndex(cell)) : std::to_string(cell)); }

// What is wrong with a map against its tileset (a missing tileset gives no tile checks).
// Mutating tools request bounded samples so a successful save can always
// report its result; the inspectors still get the complete diagnostics.
Json MapProblems(const sp::TilemapData& m, const sp::Tileset* tileset, bool* truncated = nullptr,
                 std::string tileset_warning = {}) {
    Json problems = Json::array();
    constexpr usize kPaintWarningLimit = 128;
    usize bytes_left = 64 * 1024;
    if (truncated) *truncated = false;
    const auto append = [&](std::string warning) {
        if (truncated) {
            if (problems.size() >= kPaintWarningLimit || warning.size() >= bytes_left) {
                *truncated = true;
                return false;
            }
            // Budget the escaped JSON string and its separator, not raw text.
            const usize bytes = Json(warning).dump().size() + 1;
            if (bytes > bytes_left) {
                *truncated = true;
                return false;
            }
            bytes_left -= bytes;
        }
        problems.push_back(std::move(warning));
        return true;
    };
    if ((m.width == 0 || m.height == 0) && !append("the map has no size")) return problems;
    for (const sp::TileLayer& layer : m.layers) {
        if (layer.cells.size() != static_cast<usize>(m.width) * m.height &&
            !append("layer \"" + layer.name + "\" has " + std::to_string(layer.cells.size()) + " cells, not width x height"))
            return problems;
    }
    if (tileset == nullptr) {
        if (!tileset_warning.empty()) append(std::move(tileset_warning));
        return problems;
    }
    const u32 tiles = tileset->TileCount();
    // A missing declared size is valid for older assets, unlike a known
    // textured sheet whose margins and tile dimensions leave no usable grid.
    if (tiles == 0 && !tileset->texture.IsNull() && tileset->texture_width > 0 && tileset->texture_height > 0 &&
        !append("the tileset's " + std::to_string(tileset->texture_width) + " x " +
                std::to_string(tileset->texture_height) + " texture fits no complete tile with a " +
                std::to_string(tileset->tile_width) + " x " + std::to_string(tileset->tile_height) +
                " tile size and " + std::to_string(tileset->margin) + " px margin"))
        return problems;
    // Tile and autotile encodings occupy disjoint ranges. Format diagnostics
    // only for the first occurrence of each invalid cell value.
    std::set<i32> reported;
    for (const sp::TileLayer& layer : m.layers) {
        for (const i32 cell : layer.cells) {
            if (cell == sp::kEmpty) continue;
            if (sp::IsAutotileCell(cell)) {
                if (sp::AutotileIndex(cell) >= tileset->autotiles.size() && reported.insert(cell).second &&
                    !append("layer \"" + layer.name + "\" uses autotile " + std::to_string(sp::AutotileIndex(cell)) + ", but the tileset has " + std::to_string(tileset->autotiles.size())))
                    return problems;
            } else if (tiles > 0 && static_cast<u32>(cell) >= tiles && reported.insert(cell).second &&
                       !append("layer \"" + layer.name + "\" uses tile " + std::to_string(cell) + ", but the tileset has " + std::to_string(tiles) + " tiles (0 to " + std::to_string(tiles - 1) + ")")) {
                return problems;
            }
        }
    }
    return problems;
}

// Resolve the indexed path even when the tileset cannot be decoded.
std::optional<sp::Tileset> TilesetOf(OpenProject& p, const sp::TilemapData& m, std::string* path = nullptr,
                                    std::string* error = nullptr) {
    if (m.tileset.IsNull()) return std::nullopt;
    const AssetRecord* r = p.database->Find(m.tileset);
    if (r == nullptr || r->importer != "Tileset") return std::nullopt;
    sp::Tileset t;
    if (path != nullptr) *path = r->path;
    if (!sp::LoadTileset(p.database->SourcePath(r->guid), t, error)) return std::nullopt;
    return t;
}

} // namespace

Json TilesetSampleJson() {
    sp::Tileset t;
    t.texture_width = 64;
    t.texture_height = 64;
    t.tile_width = 16;
    t.tile_height = 16;
    t.SetSolid(1, true);
    t.SetSolid(2, true);
    t.AddAutotile("Ground", {5, 5, 6, 4, 5, 5, 7, 8, 9, 9, 10, 11, 9, 9, 12, 1});
    return sp::TilesetToJson(t);
}

Json TilemapSampleJson() {
    sp::TilemapData m;
    m.Resize(8, 4);
    const usize ground = m.AddLayer("Ground");
    m.Fill(ground, 0, 0, 7, 0, sp::AutotileCell(0));
    m.Set(ground, 3, 1, 1);
    m.Set(ground, 4, 1, 1);
    const usize props = m.AddLayer("Props");
    m.layers[props].collides = false;
    m.Set(props, 1, 1, 3);
    return sp::TilemapToJson(m);
}

void RegisterTilemapTools(McpServer& server, std::shared_ptr<AssetHost> host) {
    // ---- tilesets ---------------------------------------------------------------------------------------
    server.AddTool(
        {"tileset_create",
         "Make a tileset (.atileset) from a texture in the open project: the texture is cut into equal tiles, numbered in reading order from 0 at the top left. The "
         "texture's size is read from the file. Returns the grid (columns, rows, tile count). Tiles can be flagged solid and autotile rules added with tileset_set.",
         Schema({{"path", {{"type", "string"}, {"description", "Under Content/, e.g. Tilesets/Ground (.atileset added)"}}},
                 {"texture", {{"type", "string"}, {"description", "A texture asset in the project (png, tga...)"}}},
                 {"tile_width", {{"type", "integer"}}}, {"tile_height", {{"type", "integer"}}},
                 {"margin", {{"type", "integer"}, {"description", "Pixels around the whole sheet"}}}, {"spacing", {{"type", "integer"}, {"description", "Pixels between tiles"}}},
                 {"solid_tiles", {{"type", "array"}, {"items", {{"type", "integer"}}}}}, {"overwrite", {{"type", "boolean"}}}},
                {"path", "texture", "tile_width", "tile_height"}),
         [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const std::string rel = WithExtension(CleanRelative(RequireString(args, "path")), ".atileset");
             const AssetRecord& texture_record = RequireOfType(p, args, "texture", "Texture");
             // Copied: a scan after saving rebuilds the database's records, so a reference into it would dangle.
             const std::string texture_path = texture_record.path;
             const AssetGuid texture_guid = texture_record.guid;
             const fs::path texture_file = p.database->SourcePath(texture_guid);
             sp::Tileset t;
             t.texture = texture_guid;
             auto dim = [&](const char* key, long long lo, long long hi) {
                 if (!args.contains(key)) return 0u;
                 if (!args[key].is_number_integer() || args[key].get<long long>() < lo || args[key].get<long long>() > hi) throw ToolError(std::string("\"") + key + "\" must be an integer from " + std::to_string(lo) + " to " + std::to_string(hi));
                 return args[key].get<u32>();
             };
             t.tile_width = dim("tile_width", 1, 4096);
             t.tile_height = dim("tile_height", 1, 4096);
             t.margin = dim("margin", 0, 4096);
             t.spacing = dim("spacing", 0, 4096);
             assets::ImageData image;
             if (!assets::DecodeImageFile(texture_file.string(), image)) throw ToolError("Could not read the texture " + texture_path + " to get its size");
             t.texture_width = image.width;
             t.texture_height = image.height;
             if (t.Columns() == 0 || t.Rows() == 0) throw ToolError("The tile size does not fit the " + std::to_string(image.width) + " x " + std::to_string(image.height) + " texture");
             if (args.contains("solid_tiles")) {
                 if (!args["solid_tiles"].is_array()) throw ToolError("\"solid_tiles\" must be an array of tile numbers");
                 for (const Json& s : args["solid_tiles"]) {
                     if (!s.is_number_integer() || s.get<long long>() < 0 || s.get<usize>() >= t.TileCount()) throw ToolError("\"solid_tiles\" holds tile numbers from 0 to " + std::to_string(t.TileCount() - 1));
                     RequireSolidTileId(s.get<u64>());
                     t.SetSolid(s.get<i32>(), true);
                 }
             }
             std::error_code ec;
             if (fs::exists(ContentFile(p, rel), ec) && !OptBool(args, "overwrite", false)) throw ToolError(rel + " already exists (pass overwrite)");
             SaveWithScan(p, rel, [&](const fs::path& f, std::string* e) { return sp::SaveTileset(f, t, e); });
             Json out = {{"path", rel}, {"texture", texture_path}, {"texture_size", {{"width", image.width}, {"height", image.height}}}, {"columns", t.Columns()}, {"rows", t.Rows()}, {"tile_count", t.TileCount()}};
             if (const AssetRecord* r = p.database->FindByPath(rel)) out["guid"] = assets::ToString(r->guid);
             return out;
         }});

    server.AddTool({"tileset_info", "A tileset: its texture, tile size, grid (columns, rows, tile count), which tiles are solid and its autotiles (name and the tile for each neighbour mask).",
                    Schema({{"asset", {{"type", "string"}, {"description", "Content path or GUID of an .atileset"}}}}, {"asset"}), [host](const Json& args) -> Json {
                        OpenProject& p = host->Require();
                        const AssetRecord& r = RequireOfType(p, args, "asset", "Tileset");
                        const sp::Tileset t = LoadTilesetAsset(p, r);
                        Json solid = Json::array(), autotiles = Json::array();
                        for (usize i = 0; i < t.solid.size(); ++i) {
                            if (t.solid[i] != 0) solid.push_back(i);
                        }
                        for (usize i = 0; i < t.autotiles.size(); ++i) autotiles.push_back({{"index", i}, {"name", t.autotiles[i].name}, {"tiles", t.autotiles[i].tiles}});
                        Json out = {{"path", r.path}, {"tile_size", {{"width", t.tile_width}, {"height", t.tile_height}}}, {"margin", t.margin}, {"spacing", t.spacing},
                                    {"texture_size", {{"width", t.texture_width}, {"height", t.texture_height}}}, {"columns", t.Columns()}, {"rows", t.Rows()},
                                    {"tile_count", t.TileCount()}, {"solid_tiles", solid}, {"autotiles", autotiles}};
                        if (const AssetRecord* tex = p.database->Find(t.texture)) out["texture"] = tex->path;
                        else out["texture"] = nullptr;
                        return out;
                    }});

    server.AddTool(
        {"tileset_set",
         "Edit a tileset and save it: `solid_tiles` replaces the set of solid tiles (they block in collision), `add_solid` / `remove_solid` change it, and `autotiles` "
         "replaces the autotile rules: [{name, tiles: [16 tile numbers]}] where the tile for each mask of same-kind neighbours (north 1, east 2, south 4, west 8) "
         "is listed in mask order 0..15 (0 an island, 15 surrounded; -1 draws nothing). Tile numbers must exist in the tileset, except "
         "`remove_solid` can also clear an existing collision flag outside the current tile grid.",
         Schema({{"asset", {{"type", "string"}}}, {"solid_tiles", {{"type", "array"}, {"items", {{"type", "integer"}}}}}, {"add_solid", {{"type", "array"}, {"items", {{"type", "integer"}}}}},
                 {"remove_solid", {{"type", "array"}, {"items", {{"type", "integer"}}}}}, {"autotiles", {{"type", "array"}}}},
                {"asset"}),
         [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const AssetRecord& r = RequireOfType(p, args, "asset", "Tileset");
             const std::string asset_path = r.path; // copied: the scan after saving rebuilds the records
             sp::Tileset t = LoadTilesetAsset(p, r);
             const u32 count = t.TileCount();
             auto tiles_of = [&](const char* key, bool set_solid) {
                 std::vector<i32> out;
                 if (!args[key].is_array()) throw ToolError(std::string("\"") + key + "\" must be an array of tile numbers");
                 for (const Json& s : args[key]) {
                     const auto range_error = [&] {
                         return ToolError(std::string("\"") + key + "\" holds tile numbers from 0 to " + std::to_string(count ? count - 1 : 0));
                     };
                     if (!s.is_number_integer() || (!s.is_number_unsigned() && s.get<i64>() < 0)) throw range_error();
                     const u64 tile = s.get<u64>();
                     if (count > 0 && tile >= count && (set_solid || tile >= t.solid.size() || t.solid[tile] == 0))
                         throw range_error();
                     if (set_solid) RequireSolidTileId(tile);
                     if (tile > static_cast<u64>(std::numeric_limits<i32>::max()))
                         throw ToolError("tile index exceeds the signed tile ID range");
                     out.push_back(static_cast<i32>(tile));
                 }
                 return out;
             };
             if (args.contains("solid_tiles")) {
                 t.solid.clear();
                 for (const i32 tile : tiles_of("solid_tiles", true)) t.SetSolid(tile, true);
             }
             if (args.contains("add_solid")) for (const i32 tile : tiles_of("add_solid", true)) t.SetSolid(tile, true);
             if (args.contains("remove_solid")) for (const i32 tile : tiles_of("remove_solid", false)) t.SetSolid(tile, false);
             if (args.contains("autotiles")) {
                 if (!args["autotiles"].is_array()) throw ToolError("\"autotiles\" must be an array of {name, tiles}");
                 constexpr u64 max_tile_id = std::numeric_limits<i32>::max();
                 // Legacy tilesets without grid dimensions still require an i32 tile ID.
                 const u64 max_index = count > 0 ? std::min<u64>(count - 1, max_tile_id) : max_tile_id;
                 std::vector<sp::Autotile> next;
                 for (const Json& a : args["autotiles"]) {
                     if (!a.is_object() || !a.contains("tiles") || !a["tiles"].is_array() || a["tiles"].size() != 16) throw ToolError("Each autotile needs 16 \"tiles\" (one per neighbour mask)");
                     sp::Autotile at;
                     at.name = a.value("name", std::string());
                     for (usize i = 0; i < 16; ++i) {
                         const Json& v = a["tiles"][i];
                         if (v.is_number_integer() && !v.is_number_unsigned() && v.get<i64>() == sp::kEmpty) {
                             at.tiles[i] = sp::kEmpty;
                             continue;
                         }
                         if (!v.is_number_integer() || (!v.is_number_unsigned() && v.get<i64>() < 0) ||
                             v.get<u64>() > max_index)
                             throw ToolError("Autotile \"" + at.name + "\" tile " + std::to_string(i) +
                                             " must be -1 or a tile number from 0 to " + std::to_string(max_index));
                         at.tiles[i] = v.get<i32>();
                     }
                     next.push_back(at);
                 }
                 t.autotiles = std::move(next);
             }
             SaveWithScan(p, asset_path, [&](const fs::path& f, std::string* e) { return sp::SaveTileset(f, t, e); });
             Json solid = Json::array();
             for (usize i = 0; i < t.solid.size(); ++i) {
                 if (t.solid[i] != 0) solid.push_back(i);
             }
             return {{"path", asset_path}, {"solid_tiles", solid}, {"autotiles", t.autotiles.size()}};
         }});

    // ---- tilemaps ---------------------------------------------------------------------------------------
    server.AddTool(
        {"tilemap_create",
         "Make a tilemap (.atilemap) over a tileset: width x height cells (row 0 is the bottom row, x grows right) with the named layers (default one, \"Ground\"), all empty. "
         "The 16,777,216-cell budget is shared by all layers.",
         Schema({{"path", {{"type", "string"}, {"description", "Under Content/, e.g. Levels/Cave (.atilemap added)"}}},
                 {"tileset", {{"type", "string"}, {"description", "A tileset asset in the project"}}},
                 {"width", {{"type", "integer"}, {"minimum", 1}, {"maximum", assets::kMaxTilemapCells}}},
                 {"height", {{"type", "integer"}, {"minimum", 1}, {"maximum", assets::kMaxTilemapCells}}},
                 {"layers", {{"type", "array"}, {"minItems", 1}, {"maxItems", kMaxAuthoringLayers},
                             {"items", {{"type", "string"}}}}}, {"overwrite", {{"type", "boolean"}}}},
                {"path", "tileset", "width", "height"}),
         [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const std::string rel = WithExtension(CleanRelative(RequireString(args, "path")), ".atilemap");
             const AssetRecord& tileset_record = RequireOfType(p, args, "tileset", "Tileset");
             const std::string tileset_path = tileset_record.path; // copied: the scan after saving rebuilds the records
             const AssetGuid tileset_guid = tileset_record.guid;
             const u32 width = RequireTilemapDimension(args["width"], "width");
             const u32 height = RequireTilemapDimension(args["height"], "height");
             const auto names = args.contains("layers") ? OptStrings(args, "layers") : std::vector<std::string>{"Ground"};
             if (names.empty() || names.size() > kMaxAuthoringLayers)
                 throw ToolError("\"layers\" must name 1 to 16 layers");
             RequireTilemapSize(width, height, names.size());
             std::error_code ec;
             if (fs::exists(ContentFile(p, rel), ec) && !OptBool(args, "overwrite", false)) throw ToolError(rel + " already exists (pass overwrite)");
             sp::TilemapData m;
             m.tileset = tileset_guid;
             m.Resize(width, height);
             for (const std::string& n : names) m.AddLayer(n);
             SaveWithScan(p, rel, [&](const fs::path& f, std::string* e) { return sp::SaveTilemap(f, m, e); });
             Json out = {{"path", rel}, {"tileset", tileset_path}, {"width", m.width}, {"height", m.height}, {"layers", names}};
             if (const AssetRecord* r = p.database->FindByPath(rel)) out["guid"] = assets::ToString(r->guid);
             return out;
         }});

    server.AddTool(
        {"tilemap_info",
         "A tilemap: its size, tileset, layers (cells in use, whether they collide), how often each tile and autotile is used, and problems: a tile number the tileset does not "
         "have, an autotile it lacks, a layer of the wrong size, or a missing or unreadable tileset.",
         Schema({{"asset", {{"type", "string"}, {"description", "Content path or GUID of an .atilemap"}}}}, {"asset"}), [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const AssetRecord& r = RequireOfType(p, args, "asset", "Tilemap");
             const sp::TilemapData m = LoadTilemapAsset(p, r);
             std::string tileset_path, tileset_error;
             const std::optional<sp::Tileset> tileset = TilesetOf(p, m, &tileset_path, &tileset_error);
             Json layers = Json::array();
             for (const sp::TileLayer& layer : m.layers) {
                 // Count encoded cells and format each distinct key once.
                 std::map<i32, usize> use;
                 usize used = 0;
                 for (const i32 cell : layer.cells) {
                     if (cell == sp::kEmpty) continue;
                     ++used;
                     ++use[cell];
                 }
                 Json histogram = Json::object();
                 for (const auto& [cell, n] : use) histogram[CellName(cell)] = n;
                 layers.push_back({{"name", layer.name}, {"collides", layer.collides}, {"cells_used", used}, {"usage", histogram}});
             }
             Json problems = MapProblems(m, tileset ? &*tileset : nullptr);
             if (!tileset) {
                 if (!tileset_path.empty())
                     problems.push_back("could not read tileset " + tileset_path + ": " + tileset_error);
                 else
                     problems.push_back(m.tileset.IsNull() ? "the map has no tileset" : "the map's tileset " + assets::ToString(m.tileset) + " is not a tileset in the project");
             }
             Json out = {{"path", r.path}, {"width", m.width}, {"height", m.height}, {"layers", layers}, {"problems", problems}, {"ok", problems.empty()}};
             out["tileset"] = tileset_path.empty() ? Json(nullptr) : Json(tileset_path);
             if (tileset) out["tileset_tiles"] = tileset->TileCount();
             return out;
         }});

    server.AddTool(
        {"tilemap_ascii",
         "A layer as text, top row first (so it reads like the level looks): one symbol per cell, '.' for empty, a letter or digit per distinct tile (in order of first use) and "
         "~ = + * for autotiles. Returns the rows and the legend (symbol -> cell). If `stampable` is true, tilemap_paint's ascii operation can write the rows back. With `solid`, a second grid marks cells "
         "that block ('#') through the tileset's solid tiles on the colliding layers. `legend` fixes symbols you choose: {\"#\": 5, \"~\": \"autotile:0\"}. "
         "`region` limits both grids to a rectangle in tile coordinates. A grid that definitely exceeds the result budget is rejected with a region hint. If the tileset is unavailable, solid inspection fails with the reason; plain layout remains readable.",
         Schema({{"asset", {{"type", "string"}}}, {"layer", {{"description", "Layer name or index (default: the first)"}}}, {"solid", {{"type", "boolean"}}}, {"legend", {{"type", "object"}}},
                 {"region", TileRegionSchema()}}, {"asset"}),
         [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const AssetRecord& r = RequireOfType(p, args, "asset", "Tilemap");
             const sp::TilemapData m = LoadTilemapAsset(p, r);
             const usize layer = LayerIndex(m, args);
             const TileRegion region = RequestedTileRegion(m, args);
             const auto [x0, y0, cols, row_count] = region;
             std::map<i32, char> symbol_of;
             std::set<char> taken = {'.'};
             if (args.contains("legend")) {
                 if (!args["legend"].is_object()) throw ToolError("\"legend\" must be an object of symbol to cell");
                 for (auto& [sym, value] : args["legend"].items()) {
                     if (sym.size() != 1) throw ToolError("Legend symbols are single characters");
                     const i32 cell = ParseCell(value, "A legend value");
                     if (sym[0] == ' ' || (sym[0] == '.' && cell != sp::kEmpty))
                         throw ToolError("Use '.' only for empty cells; a space skips a cell when stamping");
                     symbol_of[cell] = sym[0];
                     taken.insert(sym[0]);
                 }
             }
             const bool solid = OptBool(args, "solid", false);
             // Every row needs at least one byte per cell and two JSON quotes.
             // Refuse only results that cannot fit even before other JSON
             // overhead; the server still checks the exact serialized size.
             const u64 min_grid_bytes = (static_cast<u64>(cols) + 2) * static_cast<u64>(row_count);
             if (min_grid_bytes * (solid ? 2 : 1) >= kMaxResultBytes)
                 throw ToolError("The " + std::to_string(cols) + " x " + std::to_string(row_count) +
                                 (solid ? " ASCII layout and collision grids" : " ASCII layout") +
                                 " cannot fit in the " + std::to_string(kMaxResultBytes) +
                                 "-byte result limit; specify a smaller region in tile coordinates");
             const std::string_view tile_pool = kSymbols, auto_pool = kAutotileSymbols;
             // An overflow placeholder must never be bound in the returned
             // legend, even when the caller explicitly uses '?' for a tile.
             char overflow_marker = '?';
             if (taken.count(overflow_marker)) {
                 overflow_marker = 0;
                 for (char c = '!'; c <= '~'; ++c) {
                     if (!taken.count(c) && tile_pool.find(c) == std::string_view::npos &&
                         auto_pool.find(c) == std::string_view::npos) {
                         overflow_marker = c;
                         break;
                     }
                 }
             }
             usize next_tile = 0, next_auto = 0;
             bool overflow = false;
             auto assign = [&](i32 cell) {
                 const auto it = symbol_of.find(cell);
                 if (it != symbol_of.end()) return it->second;
                 const bool autotile = sp::IsAutotileCell(cell);
                 const std::string_view pool = autotile ? auto_pool : tile_pool;
                 usize& cursor = autotile ? next_auto : next_tile;
                 while (cursor < pool.size() && taken.count(pool[cursor])) ++cursor;
                 if (cursor == pool.size()) {
                     if (!overflow_marker) throw ToolError("Not enough distinct ASCII symbols; use a smaller region or adjust the legend");
                     overflow = true;
                     return overflow_marker;
                 }
                 const char c = pool[cursor++];
                 taken.insert(c);
                 symbol_of[cell] = c;
                 return c;
             };
             std::vector<std::string> rows;
             for (i32 y = y0 + row_count - 1; y >= y0; --y) {
                 std::string row;
                 for (i32 x = x0; x < x0 + cols; ++x) {
                     const i32 cell = m.Get(layer, x, y);
                     row.push_back(cell == sp::kEmpty ? '.' : assign(cell));
                 }
                 rows.push_back(row);
             }
             Json legend = Json::object();
             std::optional<i32> unsupported_tile;
             for (const auto& [cell, sym] : symbol_of) {
                 legend[std::string(1, sym)] = CellJson(cell);
                 if (cell > kMaxPaintTile && !unsupported_tile) unsupported_tile = cell;
             }
             legend["."] = -1;
             Json out = {{"layer", m.layers[layer].name}, {"width", cols}, {"height", row_count}, {"rows", rows}, {"legend", legend}, {"stampable", !overflow && !unsupported_tile}, {"origin", "the bottom-left cell is x 0, y 0; the first row is the top row"}};
             if (args.contains("region")) {
                 out["region"] = region.ToJson();
                 out["origin"] = "the bottom-left cell is x " + std::to_string(x0) + ", y " + std::to_string(y0) +
                                 "; the first row is the top row";
             }
             if (overflow)
                 out["note"] = "More distinct cells than symbols: '" + std::string(1, overflow_marker) +
                               "' is an unbound placeholder. Use a smaller region or supply more legend symbols before stamping.";
             if (unsupported_tile) {
                 const std::string note = "Tile ID " + std::to_string(*unsupported_tile) +
                                          " exceeds the paint limit of " + std::to_string(kMaxPaintTile) + ".";
                 out["note"] = overflow ? out["note"].get<std::string>() + " " + note : note;
             }
             if (solid) {
                 std::string tileset_path, tileset_error;
                 const std::optional<sp::Tileset> tileset = TilesetOf(p, m, &tileset_path, &tileset_error);
                 if (!tileset) {
                     if (!tileset_path.empty())
                         throw ToolError("\"solid\" could not read tileset " + tileset_path + ": " + tileset_error);
                     if (m.tileset.IsNull()) throw ToolError("\"solid\" needs a tileset, but the map has none");
                     throw ToolError("\"solid\" needs the map's tileset " + assets::ToString(m.tileset) +
                                     " to be a tileset in the project");
                 }
                 std::vector<std::string> grid;
                 for (i32 y = y0 + row_count - 1; y >= y0; --y) {
                     std::string row;
                     for (i32 x = x0; x < x0 + cols; ++x) row.push_back(sp::IsSolidAt(m, *tileset, x, y) ? '#' : '.');
                     grid.push_back(row);
                 }
                 out["solid_rows"] = grid;
             }
             return out;
         }});

    server.AddTool(
        {"tilemap_paint",
         "Edit a tilemap: `ops` run in order on a copy, and the file is written only if all succeed and the final map differs. A cell is a tile number, -1 for empty or \"autotile:N\". "
         "Operations (one key each): {set: [x, y], cell}; {fill: [x0, y0, x1, y1], cell} (a rectangle, clamped to the map); {line: [x0, y0, x1, y1], cell}; "
         "{replace: {from, to}} (every cell of one kind); {ascii: [rows, top first], legend: {symbol: cell}, at: [x, y]} stamps text with its bottom-left at `at` (default [0, 0]; "
         "spaces always skip cells and cannot appear in the legend; other symbols missing from the legend are an error; '.' is empty unless the legend says otherwise); {clear: true}; {resize: [width, height]} (keeps what fits); {add_layer: name}. "
         "Resize and add-layer operations share the same 16,777,216-cell budget as creation. "
         "Returns the cells changed and warnings for tile numbers the tileset lacks or a referenced tileset that is missing or unreadable. Warnings are sampled if large (warnings_truncated is true).",
         Schema({{"asset", {{"type", "string"}}}, {"layer", {{"description", "Layer name or index for the operations (default: the first)"}}}, {"ops", {{"type", "array"}, {"description", "[{op...}, ...]"}}}}, {"asset", "ops"}),
         [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const AssetRecord& r = RequireOfType(p, args, "asset", "Tilemap");
             const std::string asset_path = r.path; // copied: the scan after saving rebuilds the records
             sp::TilemapData m = LoadTilemapAsset(p, r);
             if (!args["ops"].is_array() || args["ops"].empty() || args["ops"].size() > 500) throw ToolError("\"ops\" must be 1 to 500 operations");
             const auto& ops = args["ops"];
             // Only action keys count; fields like "cell" and "legend" are
             // parameters. Reject ambiguity before copying or editing layers.
             constexpr std::array actions{"set", "fill", "line", "replace", "ascii", "clear", "resize", "add_layer"};
             for (usize i = 0; i < ops.size(); ++i) {
                 const Json& op = ops[i];
                 if (!op.is_object() || op.size() < 2) continue;
                 const char* first = nullptr;
                 for (const char* action : actions) {
                     if (!op.contains(action)) continue;
                     if (first)
                         throw ToolError("operation " + std::to_string(i + 1) + ": multiple actions: \"" + first +
                                         "\" and \"" + action + "\"");
                     first = action;
                 }
             }
             const bool has_resize = std::any_of(ops.begin(), ops.end(),
                                                 [](const Json& op) { return op.contains("resize"); });
             // A lone resize preserves retained cells, introduces only empty
             // cells, and doesn't count cropped cells. Mixed batches still
             // need the original layers even if the final shape is unchanged.
             const bool compare_all_layers = has_resize && !(ops.size() == 1 && ops.front().size() == 1);
             std::vector<std::vector<i32>> before_resize;
             if (compare_all_layers) {
                 before_resize.reserve(m.layers.size());
                 for (const sp::TileLayer& l : m.layers) before_resize.push_back(l.cells);
             }
             // At most one coordinate per operation; keep only first-touch values.
             const bool point_edits = std::all_of(ops.begin(), ops.end(), [](const Json& op) {
                 return op.is_object() && op.size() == 2 && op.contains("set") && op.contains("cell");
             });
             // A lone replace or clear can count writes without reconciling
             // changes that later operations might undo.
             const bool single_bulk_edit = ops.size() == 1 && ops.front().size() == 1 &&
                                           (ops.front().contains("replace") || ops.front().contains("clear"));
             std::map<usize, i32> before_points;
             std::vector<i32> before_layer;
             const u32 old_w = m.width, old_h = m.height, old_layers = static_cast<u32>(m.layers.size());
             usize layer = 0;
             bool have_layer = false;
             auto current = [&]() -> usize {
                 if (!have_layer) {
                     layer = LayerIndex(m, args);
                     if (!has_resize && !point_edits && !single_bulk_edit && layer < old_layers) before_layer = m.layers[layer].cells;
                     have_layer = true;
                 }
                 return layer;
             };
             auto coords = [&](const Json& j, usize n, const char* what) {
                 if (!j.is_array() || j.size() != n) throw ToolError(std::string(what) + " must be an array of " + std::to_string(n) + " integers");
                 std::vector<i32> out;
                 for (const Json& v : j) {
                     if (!v.is_number_integer()) throw ToolError(std::string(what) + " must be integers");
                     if (v.is_number_unsigned() ? !std::in_range<i32>(v.get<u64>()) : !std::in_range<i32>(v.get<i64>()))
                         throw ToolError(std::string(what) + " coordinates must fit in a signed 32-bit integer");
                     out.push_back(v.get<i32>());
                 }
                 return out;
             };
             usize ops_run = 0, changed = 0;
             for (const Json& op : ops) {
                 if (!op.is_object()) throw ToolError("Each operation must be an object");
                 const std::string where = "operation " + std::to_string(ops_run + 1);
                 if (op.contains("set")) {
                     const std::vector<i32> c = coords(op["set"], 2, "\"set\"");
                     if (!op.contains("cell")) throw ToolError(where + ": \"set\" needs \"cell\"");
                     const i32 cell = ParseCell(op["cell"], "\"cell\"");
                     const usize active_layer = current();
                     const i32 was = point_edits ? m.Get(active_layer, c[0], c[1]) : sp::kEmpty;
                     if (!m.Set(active_layer, c[0], c[1], cell)) throw ToolError(where + ": (" + std::to_string(c[0]) + ", " + std::to_string(c[1]) + ") is outside the " + std::to_string(m.width) + " x " + std::to_string(m.height) + " map");
                     if (point_edits) before_points.try_emplace(static_cast<usize>(c[1]) * m.width + c[0], was);
                 } else if (op.contains("fill")) {
                     const std::vector<i32> c = coords(op["fill"], 4, "\"fill\"");
                     if (!op.contains("cell")) throw ToolError(where + ": \"fill\" needs \"cell\"");
                     m.Fill(current(), std::min(c[0], c[2]), std::min(c[1], c[3]), std::max(c[0], c[2]), std::max(c[1], c[3]), ParseCell(op["cell"], "\"cell\""));
                 } else if (op.contains("line")) {
                     const std::vector<i32> c = coords(op["line"], 4, "\"line\"");
                     if (!op.contains("cell")) throw ToolError(where + ": \"line\" needs \"cell\"");
                     const i32 cell = ParseCell(op["cell"], "\"cell\"");
                     const usize active_layer = current();
                     // Clip the major-axis step interval, not the endpoints:
                     // restarting Bresenham at a clipped endpoint changes ties.
                     // Widen before subtracting: endpoints may span all of i32.
                     const i64 dx = std::abs(static_cast<i64>(c[2]) - c[0]);
                     const i64 dy = std::abs(static_cast<i64>(c[3]) - c[1]);
                     const bool x_major = dx >= dy;
                     const i64 major = x_major ? dx : dy, minor = x_major ? dy : dx;
                     const i64 a = x_major ? c[0] : c[1], b = x_major ? c[1] : c[0];
                     const i64 sa = (x_major ? c[0] < c[2] : c[1] < c[3]) ? 1 : -1;
                     const i64 sb = (x_major ? c[1] < c[3] : c[0] < c[2]) ? 1 : -1;
                     const i64 limit = x_major ? m.width : m.height;
                     if (major == 0) {
                         m.Set(active_layer, c[0], c[1], cell);
                     } else if (limit > 0) {
                         const i64 first = std::max<i64>(0, sa > 0 ? -a : a - (limit - 1));
                         const i64 last = std::min(major, sa > 0 ? limit - 1 - a : a);
                         if (first <= last) {
                             // The original strict comparisons round half ties
                             // toward the starting cell. Even the largest i32
                             // endpoint delta squared plus this bias fits u64.
                             const u64 numerator = static_cast<u64>(first) * static_cast<u64>(minor) +
                                                   static_cast<u64>((major - 1) / 2);
                             i64 offset = static_cast<i64>(numerator / static_cast<u64>(major));
                             u64 remainder = numerator % static_cast<u64>(major);
                             for (i64 step = first; step <= last; ++step) {
                                 const i32 u = static_cast<i32>(a + sa * step);
                                 const i32 v = static_cast<i32>(b + sb * offset);
                                 m.Set(active_layer, x_major ? u : v, x_major ? v : u, cell);
                                 remainder += static_cast<u64>(minor);
                                 if (remainder >= static_cast<u64>(major)) {
                                     remainder -= static_cast<u64>(major);
                                     ++offset;
                                 }
                             }
                         }
                     }
                 } else if (op.contains("replace")) {
                     if (!op["replace"].is_object() || !op["replace"].contains("from") || !op["replace"].contains("to")) throw ToolError(where + ": \"replace\" needs {from, to}");
                     const i32 from = ParseCell(op["replace"]["from"], "\"from\""), to = ParseCell(op["replace"]["to"], "\"to\"");
                     auto& cells = m.layers[current()].cells;
                     if (from != to) {
                         if (single_bulk_edit) {
                             for (i32& cell : cells) {
                                 if (cell != from) continue;
                                 cell = to;
                                 ++changed;
                             }
                         } else {
                             std::replace(cells.begin(), cells.end(), from, to);
                         }
                     }
                 } else if (op.contains("ascii")) {
                     if (!op["ascii"].is_array() || op["ascii"].empty()) throw ToolError(where + ": \"ascii\" must be an array of text rows");
                     std::map<char, i32> legend = {{'.', sp::kEmpty}};
                     if (op.contains("legend")) {
                         if (!op["legend"].is_object()) throw ToolError(where + ": \"legend\" must be an object of symbol to cell");
                         for (auto& [sym, value] : op["legend"].items()) {
                             if (sym.size() != 1) throw ToolError(where + ": legend symbols are single characters");
                             if (sym == " ") throw ToolError(where + ": a space skips a cell and cannot be mapped");
                             legend[sym[0]] = ParseCell(value, "A legend value");
                         }
                     }
                     const std::vector<i32> at = op.contains("at") ? coords(op["at"], 2, "\"at\"") : std::vector<i32>{0, 0};
                     const i32 rows = static_cast<i32>(op["ascii"].size());
                     for (i32 ri = 0; ri < rows; ++ri) {
                         if (!op["ascii"][static_cast<usize>(ri)].is_string()) throw ToolError(where + ": \"ascii\" rows must be strings");
                         const std::string row = op["ascii"][static_cast<usize>(ri)].get<std::string>();
                         const i32 y = at[1] + (rows - 1 - ri); // the first row is the top
                         for (usize ci = 0; ci < row.size(); ++ci) {
                             if (row[ci] == ' ') continue; // a space leaves the cell alone
                             const auto it = legend.find(row[ci]);
                             if (it == legend.end()) throw ToolError(where + ": the symbol '" + std::string(1, row[ci]) + "' is not in the legend");
                             if (!m.InBounds(at[0] + static_cast<i32>(ci), y)) throw ToolError(where + ": row " + std::to_string(ri + 1) + " reaches (" + std::to_string(at[0] + static_cast<i32>(ci)) + ", " + std::to_string(y) + "), outside the " + std::to_string(m.width) + " x " + std::to_string(m.height) + " map");
                             m.Set(current(), at[0] + static_cast<i32>(ci), y, it->second);
                         }
                     }
                 } else if (op.contains("clear")) {
                     if (!op["clear"].is_boolean() || !op["clear"].get<bool>())
                         throw ToolError(where + ": \"clear\" must be true");
                     auto& cells = m.layers[current()].cells;
                     if (single_bulk_edit) {
                         for (i32& cell : cells) {
                             if (cell == sp::kEmpty) continue;
                             cell = sp::kEmpty;
                             ++changed;
                         }
                     } else {
                         std::fill(cells.begin(), cells.end(), sp::kEmpty);
                     }
                 } else if (op.contains("resize")) {
                     const auto& size = op["resize"];
                     if (!size.is_array() || size.size() != 2)
                         throw ToolError(where + ": \"resize\" needs [width, height]");
                     const u32 width = RequireTilemapDimension(size[0], where + ": resize width");
                     const u32 height = RequireTilemapDimension(size[1], where + ": resize height");
                     RequireTilemapSize(width, height, m.layers.size(), where + ": ");
                     if (width != m.width || height != m.height) m.Resize(width, height);
                 } else if (op.contains("add_layer")) {
                     if (!op["add_layer"].is_string() || op["add_layer"].get<std::string>().empty()) throw ToolError(where + ": \"add_layer\" must be a name");
                     if (m.layers.size() >= kMaxAuthoringLayers) throw ToolError("A tilemap has at most 16 layers");
                     RequireTilemapSize(m.width, m.height, m.layers.size() + 1, where + ": ");
                     m.AddLayer(op["add_layer"].get<std::string>());
                 } else {
                     throw ToolError(where + ": unknown operation (set, fill, line, replace, ascii, clear, resize, add_layer)");
                 }
                 ++ops_run;
             }
             if (compare_all_layers) {
                 // Compare by coordinate: kept cells do not become edits
                 // just because their storage offsets changed.
                 for (usize l = 0; l < m.layers.size(); ++l) {
                     for (u32 y = 0; y < m.height; ++y) {
                         for (u32 x = 0; x < m.width; ++x) {
                             const i32 was = (l < before_resize.size() && x < old_w && y < old_h)
                                 ? before_resize[l][static_cast<usize>(y) * old_w + x] : sp::kEmpty;
                             if (was != m.layers[l].cells[static_cast<usize>(y) * m.width + x]) ++changed;
                         }
                     }
                 }
             } else if (have_layer && !single_bulk_edit) {
                 const auto& cells = m.layers[layer].cells;
                 if (point_edits) {
                     for (const auto& [i, was] : before_points) changed += cells[i] != was;
                 } else if (layer < old_layers) {
                     for (usize i = 0; i < cells.size(); ++i)
                         changed += cells[i] != before_layer[i];
                 } else {
                     // Layers added during this batch started with empty cells.
                     changed = static_cast<usize>(std::count_if(cells.begin(), cells.end(),
                                                               [](i32 cell) { return cell != sp::kEmpty; }));
                 }
             }
             std::string tileset_path, tileset_error;
             const std::optional<sp::Tileset> tileset = TilesetOf(p, m, &tileset_path, &tileset_error);
             std::string tileset_warning;
             if (!tileset && !tileset_path.empty())
                 tileset_warning = "could not read tileset " + tileset_path + ": " + tileset_error + "; tile IDs were not checked";
             else if (!tileset && !m.tileset.IsNull())
                 tileset_warning = "the map's tileset " + assets::ToString(m.tileset) +
                                   " is not a tileset in the project; tile IDs were not checked";
             bool warnings_truncated = false;
             Json warnings = MapProblems(m, tileset ? &*tileset : nullptr, &warnings_truncated, std::move(tileset_warning));
             const bool resized = m.width != old_w || m.height != old_h;
             const usize layers_added = m.layers.size() - old_layers;
             // A repeated or reversed edit need not rewrite the source or
             // rescan the project. Shape changes still save without cell edits.
             if (changed != 0 || resized || layers_added != 0)
                 SaveWithScan(p, asset_path, [&](const fs::path& f, std::string* e) { return sp::SaveTilemap(f, m, e); });
             return {{"path", asset_path}, {"ops_run", ops_run}, {"cells_changed", changed}, {"width", m.width}, {"height", m.height}, {"resized", resized},
                     {"layers_added", layers_added}, {"warnings", std::move(warnings)}, {"warnings_truncated", warnings_truncated}};
         }});

    server.AddTool(
        {"tilemap_preview",
         "See a tilemap: a PNG returned as an image (and saved to `path` if given), drawn from the real tile pictures of the tileset's texture, layers in order, autotiles resolved "
         "to the tile each cell would show. With `show_solid`, blocking cells across the whole map are tinted red, even if their layers are hidden. If the texture cannot be read, tiles are drawn as coloured blocks. `scale` "
         "enlarges (default: fit the longest side in about 1024 pixels when enlarging). Use `region` to preview part of a large map. "
         "Warns if the map references a missing or unreadable tileset, its referenced texture is missing or unreadable, or the source texture size differs from the saved tileset size. "
         "If a PNG cannot fit inline, a successful explicit path save returns a receipt with inline_image_omitted and png_bytes; without a path, request a smaller region or scale.",
         Schema({{"asset", {{"type", "string"}}}, {"scale", {{"type", "integer"}, {"description", "1-16"}}}, {"show_solid", {{"type", "boolean"}}}, {"layers", {{"type", "array"}, {"items", {{"type", "string"}}}, {"description", "Draw all matches for these names (empty: all layers). Do not combine with layer_indices."}}},
                 {"layer_indices", {{"type", "array"}, {"items", {{"type", "integer"}, {"minimum", 0}}},
                                     {"description", "Draw these zero-based layers (empty: all layers). Do not combine with layers."}}},
                 {"region", TileRegionSchema()},
                 {"path", {{"type", "string"}, {"description", "Also save the PNG here"}}}}, {"asset"}),
         [host](const Json& args) -> Json {
             OpenProject& p = host->Require();
             const AssetRecord& r = RequireOfType(p, args, "asset", "Tilemap");
             const sp::TilemapData m = LoadTilemapAsset(p, r);
             if (args.contains("layers") && args.contains("layer_indices"))
                 throw ToolError("Use either \"layers\" or \"layer_indices\", not both");
             std::set<std::string> only;
             for (const std::string& name : OptStrings(args, "layers")) {
                 if (only.insert(name).second &&
                     std::none_of(m.layers.begin(), m.layers.end(), [&](const sp::TileLayer& layer) { return layer.name == name; }))
                     throw ToolError("No layer named \"" + name + "\"");
             }
             std::set<usize> only_indices;
             if (args.contains("layer_indices")) {
                 const Json& indices = args["layer_indices"];
                 if (!indices.is_array()) throw ToolError("\"layer_indices\" must be an array of zero-based layer indices");
                 for (const Json& index : indices) {
                     if (!index.is_number_integer() ||
                         (!index.is_number_unsigned() && index.get<i64>() < 0) ||
                         index.get<u64>() >= m.layers.size())
                         throw ToolError("Invalid layer index " + index.dump() + " in \"layer_indices\"; map has " +
                                         std::to_string(m.layers.size()) + " layer(s)");
                     only_indices.insert(index.get<usize>());
                 }
             }
             std::string tileset_path, tileset_error;
             const std::optional<sp::Tileset> tileset = TilesetOf(p, m, &tileset_path, &tileset_error);
             const u32 tw = tileset ? tileset->tile_width : 16, th = tileset ? tileset->tile_height : 16;
             if (m.width == 0 || m.height == 0) throw ToolError("The map has no size");
             const auto [x0, y0, cols, rows] = RequestedTileRegion(m, args);
             const u64 native_width = static_cast<u64>(cols) * tw;
             const u64 native_height = static_cast<u64>(rows) * th;
             const u64 longest_side = std::max({u64{1}, native_width, native_height});
             u32 scale = static_cast<u32>(std::clamp<u64>(1024 / longest_side, 1, 8));
             if (args.contains("scale")) {
                 if (!args["scale"].is_number_integer() || args["scale"].get<long long>() < 1 || args["scale"].get<long long>() > 16) throw ToolError("\"scale\" must be an integer from 1 to 16");
                 scale = args["scale"].get<u32>();
             }
             const u64 width = native_width * scale, height = native_height * scale;
             constexpr u64 max_pixels = 16ull * 1024 * 1024;
             if (width == 0 || height == 0 || width > max_pixels / height)
                 throw ToolError("The picture would be " + std::to_string(width) + " x " + std::to_string(height) +
                                 " pixels: specify a smaller region" + (scale > 1 ? " or scale" : ""));
             assets::ImageData image;
             bool have_image = false;
             std::string preview_warning;
             if (tileset) {
                 if (const AssetRecord* tex = p.database->Find(tileset->texture)) {
                     have_image = assets::DecodeImageFile(p.database->SourcePath(tex->guid).string(), image);
                     if (!have_image) {
                         preview_warning = "could not decode tileset texture " + tex->path + "; showing placeholder art";
                     } else if (tileset->texture_width > 0 && tileset->texture_height > 0 &&
                         (image.width != tileset->texture_width || image.height != tileset->texture_height)) {
                         preview_warning = tex->path + " is " + std::to_string(image.width) + " x " + std::to_string(image.height) +
                                           " pixels, but the tileset records " + std::to_string(tileset->texture_width) + " x " +
                                           std::to_string(tileset->texture_height) + ". The game may sample different art than this preview.";
                     }
                 } else if (!tileset->texture.IsNull()) {
                     preview_warning = "tileset texture " + assets::ToString(tileset->texture) +
                                       " is not in the project; showing placeholder art";
                 }
             }
             // PNG dimensions alone can include margins or other pixels
             // outside the declared grid that the renderer will not sample.
             const u32 columns = have_image ? tileset->Columns() : 0;
             const u64 tile_count = columns != 0 ? static_cast<u64>(columns) * tileset->Rows() : 0;
             const usize row_bytes = static_cast<usize>(width) * 4;
             std::vector<u8> rgba(row_bytes * static_cast<usize>(height));
             const u32 checker_size = 4 * scale;
             // The full-map offset preserves the checkerboard phase under cropping.
             // Generate at most one row per phase, then copy it for matching rows.
             const u64 image_x = static_cast<u64>(x0) * tw * scale;
             const u64 image_y = static_cast<u64>(static_cast<i32>(m.height) - y0 - rows) * th * scale;
             std::array<const u8*, 2> checker_rows{};
             for (usize py = 0; py < height; ++py) {
                 u8* dst = rgba.data() + py * row_bytes;
                 const usize phase = ((image_y + py) / checker_size) & 1;
                 if (const u8* row = checker_rows[phase]) {
                     std::copy_n(row, row_bytes, dst);
                     continue;
                 }
                 checker_rows[phase] = dst;
                 for (usize px = 0; px < width; ++px) {
                     const bool checker = (((image_x + px) / checker_size) & 1) != phase;
                     const u8 v = checker ? 44 : 36;
                     dst[px * 4] = dst[px * 4 + 1] = v;
                     dst[px * 4 + 2] = static_cast<u8>(v + 6);
                     dst[px * 4 + 3] = 255;
                 }
             }
             auto block_color = [](i32 tile) {
                 const u32 h = static_cast<u32>(tile) * 2654435761u;
                 return std::array<u8, 3>{static_cast<u8>(80 + (h & 127)), static_cast<u8>(80 + ((h >> 8) & 127)), static_cast<u8>(80 + ((h >> 16) & 127))};
             };
             Json drawn = Json::array(), drawn_indices = Json::array();
             for (usize li = 0; li < m.layers.size(); ++li) {
                 const sp::TileLayer& layer = m.layers[li];
                 if (!only.empty() && only.count(layer.name) == 0) continue;
                 if (!only_indices.empty() && only_indices.count(li) == 0) continue;
                 drawn.push_back(layer.name);
                 drawn_indices.push_back(li);
                 for (i32 y = y0; y < y0 + rows; ++y) {
                     for (i32 x = x0; x < x0 + cols; ++x) {
                         const i32 tile = tileset ? sp::ResolveTile(m, *tileset, li, x, y) : (m.Get(li, x, y) >= 0 ? m.Get(li, x, y) : sp::kEmpty);
                         if (tile < 0) continue;
                         const usize ox = static_cast<usize>(x - x0) * tw * scale, oy = static_cast<usize>(y0 + rows - 1 - y) * th * scale;
                         u64 sx = 0, sy = 0;
                         bool sample = false;
                         if (static_cast<u32>(tile) < tile_count) {
                             sx = tileset->margin + (static_cast<u32>(tile) % columns) * (static_cast<u64>(tw) + tileset->spacing);
                             sy = tileset->margin + (static_cast<u32>(tile) / columns) * (static_cast<u64>(th) + tileset->spacing);
                             sample = sx + tw <= image.width && sy + th <= image.height;
                         }
                         if (!sample) {
                             const auto color = block_color(tile);
                             const std::array<u8, 3> edge_color = {static_cast<u8>(color[0] / 2),
                                                                  static_cast<u8>(color[1] / 2),
                                                                  static_cast<u8>(color[2] / 2)};
                             for (u32 ty = 0; ty < th * scale; ++ty) {
                                 for (u32 tx = 0; tx < tw * scale; ++tx) {
                                     const auto& rgb = (tx < scale || ty < scale) ? edge_color : color;
                                     const usize o = ((oy + ty) * width + (ox + tx)) * 4;
                                     std::copy_n(rgb.data(), 3, rgba.data() + o);
                                 }
                             }
                             continue;
                         }
                         for (u32 ty = 0; ty < th * scale; ++ty) {
                             for (u32 tx = 0; tx < tw * scale; ++tx) {
                                 const usize s = (static_cast<usize>(sy + ty / scale) * image.width + (sx + tx / scale)) * 4;
                                 const u8* pixel = image.pixels.data() + s;
                                 if (pixel[3] == 0) continue;
                                 const usize o = ((oy + ty) * width + (ox + tx)) * 4;
                                 if (pixel[3] == 255) {
                                     std::copy_n(pixel, 3, rgba.data() + o);
                                 } else {
                                     const f32 a = static_cast<f32>(pixel[3]) / 255.0f;
                                     for (usize k = 0; k < 3; ++k)
                                         rgba[o + k] = static_cast<u8>(pixel[k] * a + rgba[o + k] * (1.0f - a));
                                 }
                             }
                         }
                     }
                 }
             }
             const bool show_solid = OptBool(args, "show_solid", false);
             if (!tileset && !m.tileset.IsNull()) {
                 if (!tileset_path.empty())
                     preview_warning = "could not read tileset " + tileset_path + ": " + tileset_error + "; showing placeholder art";
                 else
                     preview_warning = "the map's tileset " + assets::ToString(m.tileset) +
                                       " is not a tileset in the project; showing placeholder art";
                 if (show_solid) preview_warning += "; collision tint could not be drawn";
             }
             if (show_solid && tileset) {
                 for (i32 y = y0; y < y0 + rows; ++y) {
                     for (i32 x = x0; x < x0 + cols; ++x) {
                         if (!sp::IsSolidAt(m, *tileset, x, y)) continue;
                         const usize ox = static_cast<usize>(x - x0) * tw * scale, oy = static_cast<usize>(y0 + rows - 1 - y) * th * scale;
                         for (u32 ty = 0; ty < th * scale; ++ty) {
                             for (u32 tx = 0; tx < tw * scale; ++tx) {
                                 const usize o = ((oy + ty) * width + (ox + tx)) * 4;
                                 rgba[o] = static_cast<u8>(rgba[o] * 0.6f + 255 * 0.4f);
                                 rgba[o + 1] = static_cast<u8>(rgba[o + 1] * 0.6f);
                                 rgba[o + 2] = static_cast<u8>(rgba[o + 2] * 0.6f);
                             }
                         }
                     }
                 }
             }
             const std::vector<u8> png = EncodePngRgba(rgba, static_cast<u32>(width), static_cast<u32>(height));
             if (png.empty()) throw ToolError("Could not encode the PNG");
             Json out = {{"width", width}, {"height", height}, {"scale", scale}, {"tile_size", {{"width", tw}, {"height", th}}}, {"layers_drawn", drawn}, {"layer_indices_drawn", drawn_indices}, {"textured", have_image}};
             if (!preview_warning.empty()) out["warnings"] = Json::array({std::move(preview_warning)});
             if (args.contains("region")) out["region"] = TileRegion{x0, y0, cols, rows}.ToJson();
             if (args.contains("path") && args["path"].is_string()) {
                 const fs::path file = args["path"].get<std::string>();
                 std::error_code ec;
                 if (file.has_parent_path()) fs::create_directories(file.parent_path(), ec);
                 std::ofstream f(file, std::ios::binary | std::ios::trunc);
                 f.write(reinterpret_cast<const char*>(png.data()), static_cast<std::streamsize>(png.size()));
                 f.close();
                 if (!f) throw ToolError("Could not write " + file.string());
                 out["path"] = args["path"];
             }
             // The server budgets the serialized text receipt plus the base64
             // payload. Check the exact sizes before encoding an image that
             // cannot be delivered, retaining a successful explicit save.
             const usize text_bytes = out.dump(2).size();
             const usize inline_bytes = (png.size() + 2) / 3 * 4;
             if (text_bytes > kMaxResultBytes || inline_bytes > kMaxResultBytes - text_bytes) {
                 if (!out.contains("path"))
                     throw ToolError("The PNG is too large to return inline; specify a smaller region or scale, or provide a path to save it");
                 out["inline_image_omitted"] = true;
                 out["png_bytes"] = png.size();
                 out["note"] = "The PNG was saved to path; the inline image was omitted because it exceeds the result limit.";
                 return out;
             }
             out["mcp_content"] = Json::array({{{"type", "image"}, {"data", Base64Encode(png)}, {"mimeType", "image/png"}}});
             return out;
         }});
}

} // namespace aether::mcp
