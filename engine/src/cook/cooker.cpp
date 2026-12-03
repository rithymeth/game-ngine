#include "aether/cook/cooker.h"

#include "aether/assets/derived_data_cache.h"
#include "aether/assets/environment.h"
#include "aether/assets/gltf_references.h"
#include "aether/assets/image.h"
#include "aether/assets/importer.h"
#include "aether/assets/tilemap_format.h"
#include "aether/assets/tileset_format.h"
#include "aether/cook/mesh_cook.h"
#include "aether/cook/texture_cook.h"
#include "aether/core/json_util.h"
#include "aether/core/log.h"
#include "aether/core/version.h"
#include "aether/platform/filesystem.h"
#include "aether/plugin/plugin.h"
#include "aether/project/project.h"
#include "aether/reflection/registry.h"
#include "aether/reflection/serialize.h"

#include <stb_image.h>

#include <algorithm>
#include <cstring>
#include <deque>
#include <fstream>
#include <functional>
#include <limits>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <set>
#include <string_view>

namespace aether::cook {

using assets::AssetDatabase;
using assets::AssetGuid;
using assets::AssetRecord;
using nlohmann::json;
namespace stdfs = std::filesystem;

const char* ConfigurationName(BuildConfiguration c) {
    switch (c) {
        case BuildConfiguration::Debug: return "Debug";
        case BuildConfiguration::Development: return "Development";
        case BuildConfiguration::Shipping: return "Shipping";
    }
    return "?";
}

bool ParseConfiguration(const std::string& name, BuildConfiguration& out) {
    std::string lower;
    for (char c : name) lower += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (lower == "debug") out = BuildConfiguration::Debug;
    else if (lower == "development" || lower == "dev") out = BuildConfiguration::Development;
    else if (lower == "shipping" || lower == "ship") out = BuildConfiguration::Shipping;
    else return false;
    return true;
}

// --- Editor-only data ---------------------------------------------------------

namespace {

struct SheetExtentCheck {
    AssetGuid texture;
    std::string sheet_path, texture_path;
    u32 width, height;
};

enum class SpriteNameKind { Frame, Clip };

struct SpriteNameCheck {
    AssetGuid atlas;
    std::string scene, entity, name;
    SpriteNameKind kind;
};

struct StoredAtlasNames {
    std::string path;
    std::unordered_set<std::string> frames, clips;
};

struct TilemapCellCheck {
    AssetGuid tileset;
    std::string map, set;
    usize layer, x, y;
    u32 tile;
};

struct Cook2DChecks {
    std::vector<SheetExtentCheck> extents;
    std::unordered_map<AssetGuid, StoredAtlasNames> atlases;
    std::unordered_map<AssetGuid, u64> tileset_grids;
    std::unordered_map<AssetGuid, usize> tileset_rule_counts;
    std::vector<TilemapCellCheck> map_cells, map_rules;
};

struct StoredTextureExtent {
    u32 width, height;
    bool cooked;
};

std::optional<StoredTextureExtent> ProbeSourceExtent(const std::vector<u8>& bytes) {
    // stbi takes a signed input length. Inspect the header only, without decoding pixels.
    if (bytes.empty() || bytes.size() > static_cast<usize>(std::numeric_limits<int>::max())) return std::nullopt;
    int width = 0, height = 0, channels = 0;
    if (!stbi_info_from_memory(bytes.data(), static_cast<int>(bytes.size()), &width, &height, &channels) ||
        width <= 0 || height == 0 || height == std::numeric_limits<int>::min()) return std::nullopt;
    if (height < 0) height = -height; // Top-down BMPs have a negative stored height.
    return StoredTextureExtent{static_cast<u32>(width), static_cast<u32>(height), false};
}

std::optional<u32> SheetPixels(const json& value) {
    if (!value.is_number()) return std::nullopt;
    const f64 n = value.get<f64>();
    if (!(n >= 0 && n <= std::numeric_limits<u32>::max())) return std::nullopt;
    const auto pixels = static_cast<u32>(n);
    return n == pixels ? std::optional{pixels} : std::nullopt;
}

std::string CheckSpriteCrops(const json& document, u32 width, u32 height) {
    const auto frames = document.find("frames");
    if (frames == document.end() || !frames->is_array()) return {};
    for (usize i = 0; i < frames->size(); ++i) {
        const auto& frame = (*frames)[i];
        if (!frame.is_object()) continue;
        const auto pixels = [&](const char* key) -> std::optional<u32> {
            const auto found = frame.find(key);
            return found == frame.end() ? std::optional<u32>{0} : SheetPixels(*found);
        };
        const auto x = pixels("x"), y = pixels("y"), w = pixels("w"), h = pixels("h");
        if (!x || !y || !w || !h || *w == 0 || *h == 0) continue;
        if (static_cast<u64>(*x) + *w > width || static_cast<u64>(*y) + *h > height) {
            const auto name = frame.find("name");
            const std::string label = name != frame.end() && name->is_string() ? "'" + name->get<std::string>() + "'" :
                                      "#" + std::to_string(i + 1);
            return "frame " + label + " is outside the " + std::to_string(width) + "x" +
                   std::to_string(height) + " atlas bounds";
        }
    }
    return {};
}

std::unordered_set<std::string> CollectAtlasNames(const json& document, const char* field) {
    std::unordered_set<std::string> result;
    const auto entries = document.find(field);
    if (entries == document.end() || !entries->is_array()) return result;
    for (const auto& entry : *entries) {
        const auto name = entry.find("name");
        if (name != entry.end() && name->is_string() && !name->get_ref<const std::string&>().empty())
            result.insert(name->get_ref<const std::string&>());
    }
    return result;
}

void CollectSpriteNameChecks(const json& document, const std::string& scene, std::vector<SpriteNameCheck>& checks) {
    const auto entities = document.find("entities");
    if (entities == document.end() || !entities->is_array()) return;
    usize index = 0;
    for (const auto& entity : *entities) {
        ++index;
        const auto components = entity.find("components");
        if (components == entity.end() || !components->is_object()) continue;
        const auto sprite = components->find("Sprite");
        if (sprite == components->end() || !sprite->is_object()) continue;
        const auto animator = components->find("SpriteAnimator");
        const bool animated = animator != components->end();
        // An animator may intentionally replace an unrendered start frame.
        const auto& owner = animated ? *animator : *sprite;
        const auto name = owner.find(animated ? "clip" : "frame"), atlas = sprite->find("atlas");
        if (name == owner.end() || !name->is_string() || name->get_ref<const std::string&>().empty() ||
            atlas == sprite->end() || !atlas->is_string()) continue;
        AssetGuid guid;
        if (!assets::ParseAssetGuid(atlas->get_ref<const std::string&>(), guid) || guid.IsNull()) continue;
        std::string location = "on entity #" + std::to_string(index);
        if (const auto id = entity.find("guid"); id != entity.end() && id->is_string())
            location += " (" + id->get_ref<const std::string&>() + ")";
        checks.push_back({guid, scene, std::move(location), name->get<std::string>(),
                          animated ? SpriteNameKind::Clip : SpriteNameKind::Frame});
    }
}

std::string CheckSpriteClipFrames(const json& document, const std::unordered_set<std::string>& frame_names) {
    const auto clips = document.find("clips");
    if (clips == document.end() || !clips->is_array() || clips->empty()) return {};
    for (const auto& clip : *clips) {
        const auto refs = clip.find("frames");
        if (refs == clip.end() || !refs->is_array()) continue;
        const auto name = clip.find("name");
        const std::string label = name != clip.end() && name->is_string() ? "clip '" + name->get<std::string>() + "'" : "a clip";
        for (const auto& ref : *refs) {
            if (ref.is_string() && !frame_names.contains(ref.get_ref<const std::string&>()))
                return label + " uses the missing frame '" + ref.get_ref<const std::string&>() + "'";
        }
    }
    return {};
}

u64 TilesetGridCount(const json& document, u32 width, u32 height) {
    const auto tile = document.find("tile_size");
    if (tile == document.end() || !tile->is_array() || tile->size() != 2) return {};
    const auto optional_pixels = [&](const char* name) -> std::optional<u32> {
        const auto entry = document.find(name);
        return entry == document.end() ? std::optional<u32>{0} : SheetPixels(*entry);
    };
    const auto cell_w = SheetPixels((*tile)[0]), cell_h = SheetPixels((*tile)[1]);
    const auto margin = optional_pixels("margin"), spacing = optional_pixels("spacing");
    if (!cell_w || !cell_h || *cell_w == 0 || *cell_h == 0 || !margin || !spacing) return {};
    const auto grid_axis = [&](u64 size, u64 cell_size) -> u64 {
        const u64 border = 2ull * *margin;
        if (size < border) return 0;
        return (size - border + *spacing) / (cell_size + *spacing);
    };
    // Same complete-cell and signed tile ID rules as the runtime Tileset.
    return std::min(grid_axis(width, *cell_w) * grid_axis(height, *cell_h),
                    static_cast<u64>(std::numeric_limits<i32>::max()) + 1);
}

std::string CheckTilesetGridRefs(const json& document, u64 count) {
    if (count == 0) return {}; // Only validate references in a defined grid.
    if (const auto solid = document.find("solid"); solid != document.end() && solid->is_array()) {
        for (const auto& value : *solid) {
            if (const auto index = SheetPixels(value); index && *index >= count)
                return "solid tile index " + std::to_string(*index) + " is outside its " +
                       std::to_string(count) + "-tile grid";
        }
    }
    if (const auto autotiles = document.find("autotiles"); autotiles != document.end() && autotiles->is_array()) {
        for (const auto& rule : *autotiles) {
            const auto variants = rule.find("tiles");
            if (variants == rule.end() || !variants->is_array() || variants->size() != 16) continue;
            for (usize mask = 0; mask < variants->size(); ++mask) {
                // Negative values, including the intentional empty sentinel, are not concrete tiles.
                if (const auto index = SheetPixels((*variants)[mask]); index && *index >= count) {
                    const auto name = rule.find("name");
                    const std::string label = name != rule.end() && name->is_string() ?
                        "autotile '" + name->get<std::string>() + "'" : "an autotile";
                    return label + " mask " + std::to_string(mask) + " uses tile index " + std::to_string(*index) +
                           " outside its " + std::to_string(count) + "-tile grid";
                }
            }
        }
    }
    return {};
}

std::string CheckTilemapDimensionsAndLayerSizes(const json& document) {
    const auto size = document.find("size");
    if (size == document.end() || !size->is_array() || size->size() != 2)
        return "a tilemap needs a size array with two dimensions";
    const auto dimension = [](const json& value) -> std::optional<u32> {
        if (!value.is_number_integer() || (!value.is_number_unsigned() && value.get<i64>() < 0))
            return std::nullopt;
        const auto count = value.get<u64>();
        if (count > assets::kMaxTilemapCells) return std::nullopt;
        return static_cast<u32>(count);
    };
    const auto width = dimension((*size)[0]), height = dimension((*size)[1]);
    if (!width || !height)
        return "tilemap size needs two non-negative integers no greater than " + std::to_string(assets::kMaxTilemapCells);
    const u64 expected = static_cast<u64>(*width) * *height;
    if (expected > assets::kMaxTilemapCells)
        return "tilemap size exceeds the " + std::to_string(assets::kMaxTilemapCells) + "-cell limit";
    const auto layers = document.find("layers");
    if (layers == document.end()) return {};
    usize i = 0;
    // Iterate as the loader does, including legacy keyed collections of layers.
    for (const auto& layer : *layers) {
        ++i;
        const auto numbered = [&] { return "layer #" + std::to_string(i); };
        if (!layer.is_object()) return numbered() + " must be an object";
        const auto name = layer.find("name");
        if (name != layer.end() && !name->is_string()) return numbered() + " needs a string name";
        const auto label = [&] {
            return name != layer.end() && !name->get_ref<const std::string&>().empty()
                ? "layer '" + name->get<std::string>() + "'" : numbered();
        };
        const auto collides = layer.find("collides");
        if (collides != layer.end() && !collides->is_boolean()) return label() + " needs a boolean collides flag";
        const auto cells = layer.find("cells");
        const bool not_array = cells != layer.end() && !cells->is_array();
        // Like the runtime loader, an absent field means no cells.
        const usize actual = cells == layer.end() ? 0 : cells->size();
        if (not_array) return label() + " needs a cells array";
        if (actual != expected)
            return label() + " has " + std::to_string(actual) + " cells, expected " + std::to_string(expected) +
                   " for a " + std::to_string(*width) + "x" + std::to_string(*height) + " map";
        if (actual == 0) continue;
        const auto& values = cells->get_ref<const json::array_t&>();
        for (usize offset = 0; offset < values.size(); ++offset) {
            const auto& value = values[offset];
            // The runtime's legacy integer conversion also accepts booleans and fractions.
            if (value.is_number() || value.is_boolean()) continue;
            return label() + " cell (" + std::to_string(offset % *width) + ", " +
                   std::to_string(offset / *width) + ") needs a number, found " + value.type_name();
        }
    }
    return {};
}

void CollectTilemapCells(const json& document, const AssetRecord& record,
                         const AssetRecord& tileset, Cook2DChecks& checks) {
    const auto size = document.find("size"), layers = document.find("layers");
    if (size == document.end() || !size->is_array() || size->size() != 2 ||
        layers == document.end() || (!layers->is_array() && !layers->is_object())) return;
    const auto w = SheetPixels((*size)[0]), h = SheetPixels((*size)[1]);
    if (!w || !h || *w == 0 || *h == 0) return;
    const u64 cell_count = static_cast<u64>(*w) * *h;
    struct CellWitness { usize layer, offset; u32 index; };
    std::optional<CellWitness> highest_tile, highest_rule;
    // Match the loader's iteration order for legacy keyed layers too.
    usize layer_index = 0;
    for (const auto& layer : *layers) {
        const usize l = layer_index++;
        const auto cells = layer.find("cells");
        if (cells == layer.end() || !cells->is_array() || cells->size() != cell_count) continue;
        const auto& values = cells->get_ref<const json::array_t&>();
        for (usize i = 0; i < values.size(); ++i) {
            const auto remember = [&](std::optional<CellWitness>& highest, u32 index) {
                if (!highest || index > highest->index) highest = CellWitness{l, i, index};
            };
            const auto& value = values[i];
            if (value.is_number_unsigned()) {
                const auto tile = value.get<u64>();
                if (tile <= std::numeric_limits<u32>::max())
                    remember(highest_tile, static_cast<u32>(tile));
                continue;
            }
            i64 cell;
            if (value.is_number_integer()) {
                cell = value.get<i64>();
            } else if (value.is_boolean()) {
                cell = value.get<bool>() ? 1 : 0;
            } else if (value.is_number_float()) {
                // Continue checking the historically validated whole tile IDs.
                if (const auto tile = SheetPixels(value)) {
                    remember(highest_tile, *tile);
                    continue;
                }
                // The legacy decoder truncates toward zero. Do not cast if the
                // truncated result would be outside the signed cell range.
                const f64 n = value.get<f64>();
                if (!(n > std::numeric_limits<i32>::min() - 1.0 &&
                      n < std::numeric_limits<i32>::max() + 1.0)) continue;
                cell = static_cast<i32>(n);
            } else {
                continue;
            }
            if (cell >= 0 && cell <= std::numeric_limits<u32>::max()) {
                remember(highest_tile, static_cast<u32>(cell));
            } else if (cell <= -2 && cell >= std::numeric_limits<i32>::min()) {
                // Tilemap format: -1 is empty; -2 encodes autotile rule 0.
                remember(highest_rule, static_cast<u32>(-2 - cell));
            }
        }
    }
    // Keep one witness for the largest referenced index of each kind per map.
    const auto record_witness = [&](const std::optional<CellWitness>& wtn, std::vector<TilemapCellCheck>& out) {
        if (wtn) out.push_back({tileset.guid, record.path, tileset.path, wtn->layer,
                                wtn->offset % *w, wtn->offset / *w, wtn->index});
    };
    record_witness(highest_tile, checks.map_cells);
    record_witness(highest_rule, checks.map_rules);
}

// Check 2D headers and typed references without linking Sprite2D. A tileset or
// sprite atlas can be compared to the exact texture dimensions in this cook.
std::string Check2DReference(const AssetRecord& record, const std::vector<u8>& bytes,
                             const AssetDatabase& database, Cook2DChecks& checks) {
    const bool tilemap = record.importer == "Tilemap";
    if (!tilemap && record.importer != "SpriteAtlas" && record.importer != "Tileset") return {};
    const auto document = json::parse(bytes.begin(), bytes.end(), nullptr, false);
    if (document.is_discarded()) return "isn't valid JSON";
    const auto type = document.find("$type");
    if (!document.is_object() || type == document.end() || *type != record.importer)
        return "expected a " + record.importer + " JSON object";
    if (tilemap && JsonVersion(document) > assets::kTilemapFormatVersion)
        return "saved by a newer version of the engine (tilemap format " + std::to_string(JsonVersion(document)) +
               ", supported up to " + std::to_string(assets::kTilemapFormatVersion) + ")";
    if (record.importer == "SpriteAtlas") {
        StoredAtlasNames names{record.path, CollectAtlasNames(document, "frames"), CollectAtlasNames(document, "clips")};
        const auto& stored = checks.atlases.emplace(record.guid, std::move(names)).first->second;
        const auto clip_problem = CheckSpriteClipFrames(document, stored.frames);
        if (!clip_problem.empty()) return clip_problem;
    } else if (!tilemap) {
        // The file limit applies even to tilesets with no texture grid.
        if (const auto solid = document.find("solid"); solid != document.end() && solid->is_array()) {
            for (const auto& value : *solid) {
                if (value.is_number_integer() && (value.is_number_unsigned() || value.get<i64>() >= 0) &&
                    value.get<u64>() >= assets::kTilesetSolidIdLimit)
                    return "solid tile index " + std::to_string(value.get<u64>()) + " exceeds the tileset format limit";
            }
        }
        const auto rules = document.find("autotiles");
        if (rules == document.end() || rules->is_array())
            checks.tileset_rule_counts.emplace(record.guid, rules == document.end() ? 0 : rules->size());
    }

    // Preserve the specific diagnostic for an invalid typed reference.
    const auto map_problem = [&] {
        return tilemap ? CheckTilemapDimensionsAndLayerSizes(document) : std::string{};
    };
    const std::string field = tilemap ? "tileset" : "texture";
    const std::string expected = tilemap ? "Tileset" : "Texture";
    const auto value = document.find(field);
    if (value == document.end()) return map_problem(); // Optional in the runtime schema.
    if (!value->is_string()) return field + " is not a valid GUID";
    const auto& text = value->get_ref<const std::string&>();
    if (text.empty()) return map_problem();
    AssetGuid guid;
    if (!assets::ParseAssetGuid(text, guid)) return field + " is not a valid GUID";
    if (guid.IsNull()) return map_problem();
    // Missing GUIDs are already reported by CollectCookSet.
    const AssetRecord* dependency = database.Find(guid);
    if (dependency && !dependency->missing) {
        if (dependency->importer != expected)
            return field + " expects " + expected + ", but " + dependency->path + " is " + dependency->importer;
        if (tilemap) {
            if (auto problem = map_problem(); !problem.empty()) return problem;
            CollectTilemapCells(document, record, *dependency, checks);
            return {};
        }
        u32 width = 0, height = 0;
        if (record.importer == "Tileset") {
            const auto size = document.find("texture_size");
            if (size != document.end() && size->is_array() && size->size() == 2) {
                width = SheetPixels((*size)[0]).value_or(0);
                height = SheetPixels((*size)[1]).value_or(0);
            }
        } else if (record.importer == "SpriteAtlas") {
            const auto w = document.find("width"), h = document.find("height");
            if (w != document.end() && h != document.end()) {
                width = SheetPixels(*w).value_or(0);
                height = SheetPixels(*h).value_or(0);
            }
        }
        if (width != 0 && height != 0) {
            if (record.importer == "SpriteAtlas") {
                const auto crop_problem = CheckSpriteCrops(document, width, height);
                if (!crop_problem.empty()) return crop_problem;
            } else if (record.importer == "Tileset") {
                const u64 count = TilesetGridCount(document, width, height);
                const auto grid_problem = CheckTilesetGridRefs(document, count);
                if (!grid_problem.empty()) return grid_problem;
                if (count != 0) checks.tileset_grids.emplace(record.guid, count);
            }
            checks.extents.push_back({guid, record.path, dependency->path, width, height});
        }
    }
    return map_problem();
}

// A sound is decoded by the audio module at run time, which the cooker does not link: check the container
// here so a broken file is reported at cook time. Empty if the header looks right, else the reason.
std::string CheckSoundHeader(const std::string& path, const std::vector<u8>& bytes) {
    const auto starts = [&](const char* magic, usize at = 0) {
        const usize n = std::char_traits<char>::length(magic);
        return bytes.size() >= at + n && std::equal(magic, magic + n, bytes.begin() + static_cast<std::ptrdiff_t>(at));
    };
    const auto ext = [&](const char* e) { return path.size() >= std::strlen(e) && path.compare(path.size() - std::strlen(e), std::string::npos, e) == 0; };
    if (ext(".wav")) {
        if (!starts("RIFF") || !starts("WAVE", 8)) return "not a RIFF/WAVE file";
        bool fmt = false, data = false;
        u32 format = 0, channels = 0, bits = 0;
        for (usize at = 12; at + 8 <= bytes.size();) {
            const u32 size = static_cast<u32>(bytes[at + 4]) | static_cast<u32>(bytes[at + 5]) << 8 | static_cast<u32>(bytes[at + 6]) << 16 | static_cast<u32>(bytes[at + 7]) << 24;
            if (starts("fmt ", at) && !fmt && size >= 16 && bytes.size() >= at + 8 + 16) {
                const auto u16at = [&](usize o) { return static_cast<u32>(bytes[at + 8 + o]) | static_cast<u32>(bytes[at + 8 + o + 1]) << 8; };
                format = u16at(0);
                channels = u16at(2);
                bits = u16at(14);
                // WAVE_FORMAT_EXTENSIBLE: the real format code starts the sub-format GUID.
                if (format == 0xFFFE && size >= 40 && bytes.size() >= at + 8 + 40) format = u16at(24);
            }
            fmt |= starts("fmt ", at);
            data |= starts("data", at);
            at += 8 + static_cast<usize>(size) + (size & 1u);
        }
        if (!fmt || !data) return "the WAVE file has no fmt or data chunk (truncated or corrupt)";
        // The same limits the decoder (audio/sound.cpp) enforces, so what cooks is what plays.
        if (format != 0) {
            if (format != 1 && format != 3) return "unsupported WAV encoding (only PCM and 32-bit float)";
            if (channels < 1 || channels > 2) return "only mono and stereo WAVs are supported (this one has " + std::to_string(channels) + " channels)";
            const bool ok_bits = format == 3 ? bits == 32 : (bits == 8 || bits == 16 || bits == 24 || bits == 32);
            if (!ok_bits) return "unsupported sample size (" + std::to_string(bits) + " bits)";
        }
    } else if (ext(".ogg")) {
        if (!starts("OggS")) return "not an Ogg file";
    } else if (ext(".flac")) {
        if (!starts("fLaC")) return "not a FLAC file";
    } else if (ext(".mp3")) {
        const bool frame = bytes.size() >= 2 && bytes[0] == 0xFF && (bytes[1] & 0xE0) == 0xE0;
        if (!starts("ID3") && !frame) return "not an MP3 file (no ID3 tag or frame sync)";
    }
    return {};
}

usize StripValue(json& value, const reflect::TypeInfo& type) {
    usize removed = 0;
    if (type.kind == reflect::TypeKind::Struct && value.is_object()) {
        for (const reflect::FieldInfo& field : type.fields) {
            const auto it = value.find(field.name);
            if (it == value.end()) continue;
            if (field.HasFlag(reflect::Field_EditorOnly)) {
                value.erase(it);
                ++removed;
            } else if (field.type) {
                removed += StripValue(*it, *field.type);
            }
        }
    } else if (type.kind == reflect::TypeKind::Struct && value.is_array() && type.serialize_as_array) {
        // Positional: nothing can be removed without shifting the rest.
    } else if (type.kind == reflect::TypeKind::Array && value.is_array() && type.element) {
        for (json& element : value) removed += StripValue(element, *type.element);
    }
    return removed;
}

} // namespace

usize StripEditorOnly(json& document) {
    usize removed = 0;
    const auto entities = document.find("entities");
    if (entities == document.end() || !entities->is_array()) return 0;
    for (json& entity : *entities) {
        const auto components = entity.find("components");
        if (components == entity.end() || !components->is_object()) continue;
        for (auto it = components->begin(); it != components->end(); ++it) {
            if (const reflect::TypeInfo* type = reflect::TypeRegistry::Find(it.key())) {
                removed += StripValue(it.value(), *type);
            }
        }
    }
    return removed;
}

// --- What to cook ----------------------------------------------------------------

std::vector<AssetGuid> CollectCookSet(const AssetDatabase& database,
                                      const std::vector<std::pair<std::string, std::string>>& roots,
                                      const std::filesystem::path& content,
                                      std::map<AssetGuid, std::string>& reasons, std::vector<std::string>& warnings,
                                      std::set<std::string>& extra) {
    std::deque<AssetGuid> queue;
    const auto include = [&](const AssetGuid& guid, const std::string& reason) {
        if (guid.IsNull() || reasons.count(guid)) return;
        reasons[guid] = reason;
        queue.push_back(guid);
    };
    const std::vector<const AssetRecord*> all = database.All();
    for (const auto& [requested, reason] : roots) {
        const bool folder = !requested.empty() && (requested.back() == '/' || requested.back() == '\\');
        // Asset roots are always relative to Content. Preserve a trailing
        // separator's folder meaning while canonicalizing platform spelling.
        std::string root = pak::NormalizePath(requested);
        if (root.empty() || requested.front() == '/' || requested.front() == '\\') {
            warnings.push_back("Expected a content-relative path for " + reason + ": " + requested);
            continue;
        }
        if (folder) {
            root += '/';
            usize matched = 0;
            for (const AssetRecord* record : all) {
                if (!record->IsSubAsset() && !record->missing && record->path.compare(0, root.size(), root) == 0) {
                    include(record->guid, reason);
                    ++matched;
                }
            }
            // A folder on the always-cook list means the folder, not only the
            // files an importer claims. A font's licence, a readme, or a data
            // file a script opens by name is not an asset, and used to be left
            // out of the package without a word.
            std::error_code walk_ec;
            for (std::filesystem::recursive_directory_iterator it(content / root, walk_ec), end;
                 !walk_ec && it != end; it.increment(walk_ec)) {
                if (!it->is_regular_file()) continue;
                const std::string relative = it->path().lexically_relative(content).generic_string();
                if (relative.size() > 6 && relative.compare(relative.size() - 6, 6, ".ameta") == 0) continue;
                if (database.FindByPath(relative) != nullptr) continue; // an asset: taken above
                extra.insert(relative);
            }
            if (walk_ec) {
                warnings.push_back("Can't read the folder " + root + ": " + walk_ec.message());
            } else if (matched == 0 && extra.empty()) {
                warnings.push_back("Nothing to cook in folder " + root);
            }
        } else if (const AssetRecord* record = database.FindByPath(root)) {
            if (record->missing) {
                warnings.push_back(root + " (" + reason + ") is missing its source file");
            } else {
                include(record->guid, reason);
            }
        } else if (std::error_code file_ec; std::filesystem::is_regular_file(content / root, file_ec)) {
            extra.insert(root); // a file no importer claims (a material graph, a data file): carried as it is, like the files of a folder
            // A material graph names its textures by asset GUID inside the file, which nothing else would follow: they come with it. So do an instance's
            // parents (a path), up the chain, and the textures its overrides name.
            const auto ends_with = [](const std::string& text, const char* suffix) { const usize n = std::strlen(suffix); return text.size() >= n && text.compare(text.size() - n, n, suffix) == 0; };
            std::function<void(const std::string&, usize)> follow = [&](const std::string& file, usize depth) {
                if (depth > 16 || !(ends_with(file, ".amat") || ends_with(file, ".amati"))) return;
                std::ifstream stream(content / file, std::ios::binary);
                const json graph = json::parse(stream, nullptr, /*allow_exceptions=*/false);
                if (!graph.is_object()) return;
                const auto texture = [&](const json& value) {
                    AssetGuid guid;
                    if (value.is_string() && assets::ParseAssetGuid(value.get<std::string>(), guid)) include(guid, "texture of " + file);
                };
                if (graph.contains("parameters") && graph["parameters"].is_array()) {
                    for (const json& parameter : graph["parameters"]) {
                        if (parameter.is_object() && parameter.value("type", "") == "texture" && parameter.contains("texture")) texture(parameter["texture"]);
                    }
                }
                if (graph.contains("parameters") && graph["parameters"].is_object()) { // an instance: its overrides, and its parent
                    for (const auto& entry : graph["parameters"].items()) {
                        if (entry.value().is_object() && entry.value().contains("texture")) texture(entry.value()["texture"]);
                    }
                }
                const std::string parent = graph.value("parent", "");
                std::error_code parent_ec;
                if (!parent.empty() && std::filesystem::is_regular_file(content / parent, parent_ec) && extra.insert(parent).second) follow(parent, depth + 1);
            };
            follow(root, 0);
        } else {
            warnings.push_back(root + " (" + reason + ") isn't an asset in the content folder");
        }
    }
    // String tables are referenced by no asset, so without this they'd have
    // to be listed by hand and a forgotten one would silently lose its text.
    for (const AssetRecord* record : all) {
        if (!record->IsSubAsset() && !record->missing && record->importer == "StringTable") include(record->guid, "localization");
        // Gameplay effects are applied by name from Blueprints, so nothing references them either.
        if (!record->IsSubAsset() && !record->missing && record->importer == "GameplayEffect") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "GameplayAbility") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "ItemDefinition") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "QuestDefinition") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "RecipeDefinition") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "LootTableDefinition") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "DialogueDefinition") include(record->guid, "gameplay");
        if (!record->IsSubAsset() && !record->missing && record->importer == "AchievementDefinition") include(record->guid, "gameplay");
    }
    std::vector<AssetGuid> result;
    while (!queue.empty()) {
        const AssetGuid guid = queue.front();
        queue.pop_front();
        const AssetRecord* record = database.Find(guid);
        if (!record) continue;
        if (record->IsSubAsset()) {
            // A sub-asset ships as its source (which brings the rest along).
            include(record->parent, reasons[guid]);
            continue;
        }
        result.push_back(guid);
        for (const AssetGuid& dependency : record->dependencies) {
            const AssetRecord* dep = database.Find(dependency);
            if (!dep || dep->missing) {
                warnings.push_back(record->path + " refers to a missing asset " + assets::ToString(dependency));
                continue;
            }
            include(dependency, "used by " + record->path);
        }
    }
    std::sort(result.begin(), result.end(), [&](const AssetGuid& a, const AssetGuid& b) {
        return database.Find(a)->path < database.Find(b)->path;
    });
    return result;
}

// --- Cook ------------------------------------------------------------------------
namespace {

// Bump when CookMesh or SaveAmesh gives different bytes for the same mesh and settings, so cached meshes from before are not reused.
constexpr u32 kMeshCookCacheVersion = 1;

// Everything in MeshCookSettings that decides the cooked bytes, for the derived data cache key.
std::string MeshCookSettingsKey(const MeshCookSettings& s) {
    json key{{"max_vertices", s.meshlets.max_vertices},
                {"max_triangles", s.meshlets.max_triangles},
                {"cone_weight", s.meshlets.cone_weight},
                {"ratios", s.lods.ratios},
                {"target_error", s.lods.target_error},
                {"lock_border", s.lods.lock_border},
                {"build_lods", s.build_lods},
                {"build_meshlets", s.build_meshlets},
                {"build_hlod", s.build_hlod},
                {"hlod_cluster_radius", s.hlod_cluster_radius}};
    // Preserve the existing cache keys when clusters are disabled. Enabled
    // cooks use a separate key containing every hierarchy parameter.
    if (s.build_clusters) {
        const auto& c = s.clusters;
        // Revision 3 restores original corner indices at the leaves.
        key["clusters"] = {{"algorithm", 3},
                           {"max_vertices", c.meshlets.max_vertices},
                           {"max_triangles", c.meshlets.max_triangles},
                           {"cone_weight", c.meshlets.cone_weight},
                           {"group_size", c.group_size},
                           {"reduction", c.reduction},
                           {"min_progress", c.min_progress},
                           {"max_levels", c.max_levels}};
    }
    return key.dump();
}

} // namespace


CookReport Cook(const CookOptions& options) {
    CookReport report;
    const auto fail = [&](const std::string& message) {
        report.ok = false;
        report.error = message;
        AETHER_LOG_ERROR("Cook", "%s", message.c_str());
        return report;
    };

    const auto progress = [&](f32 fraction, const std::string& stage) {
        if (options.progress) options.progress(fraction, stage);
    };
    const auto cancelled = [&] { return options.cancel && options.cancel->load(); };

    // pak_name is a filename stem, not an output path. A relative traversal
    // here would bypass Package's staging directory before verification.
    if (options.pak_name.empty() || options.pak_name.find_first_of("/\\:") != std::string::npos ||
        options.pak_name.find('\0') != std::string::npos) {
        return fail("Invalid pak name: expected a single filename stem without path separators, ':' or NUL");
    }

    if (options.cook_clusters && (!options.include_imported || !options.cook_meshes)) {
        return fail("Cluster baking requires imported and cooked meshes");
    }

    progress(0.0f, "Scanning the project");
    ProjectSettings settings;
    std::string error;
    if (!LoadProject(options.project_file, settings, &error, &report.warnings)) {
        return fail("Can't load " + options.project_file.string() + ": " + error);
    }
    const ProjectPaths paths = ProjectPaths::ForFile(options.project_file);
    AssetDatabase database(paths.content);
    const assets::ScanResult scan = database.Scan();
    report.warnings.insert(report.warnings.end(), scan.warnings.begin(), scan.warnings.end());

    // The project's plugins: what the game starts, and their content.
    plugin::PluginManager plugins;
    if (!plugin::ResolveProjectPlugins(options.project_file, plugins, &error, &report.warnings)) {
        return fail("Plugins: " + error);
    }
    for (const plugin::PluginInfo* p : plugins.Enabled()) report.plugins.push_back(p->descriptor.name);
    report.modules = plugins.ModuleOrder(/*runtime=*/true, /*editor=*/false);

    const bool dlc = !options.dlc_name.empty();
    if (dlc && pak::NormalizePath(options.dlc_name) != options.dlc_name) return fail("Invalid DLC name '" + options.dlc_name + "'");
    std::vector<pak::PakKey> keys;
    if (options.encryption_key) keys.push_back(*options.encryption_key);

    std::vector<std::pair<std::string, std::string>> roots;
    if (dlc) {
        for (const std::string& path : options.always_cook) roots.push_back({path, "DLC " + options.dlc_name});
        if (roots.empty()) return fail("Nothing to cook: a DLC cooks its always_cook roots, and none were given");
    } else {
        if (settings.startup_scene.empty()) {
            report.warnings.push_back("The project has no startup scene");
        } else {
            roots.push_back({settings.startup_scene, "startup scene"});
        }
        for (const std::string& path : settings.always_cook) roots.push_back({path, "always cook"});
        for (const std::string& path : options.always_cook) roots.push_back({path, "always cook"});
        if (roots.empty()) return fail("Nothing to cook: set a startup scene or always_cook");
    }

    std::map<AssetGuid, std::string> reasons;
    // Files that are not assets but still have to ship: a model's sidecars, and
    // anything in a folder that is on the always-cook list.
    std::set<std::string> extra;
    std::vector<AssetGuid> cook_set = CollectCookSet(database, roots, paths.content, reasons, report.warnings, extra);
    if (dlc && !options.dlc_base.empty()) {
        // What the base game ships already stays out of the DLC.
        pak::PakReader base;
        if (!base.Open(options.dlc_base.string(), &error, keys)) return fail("Can't open the base archive: " + error);
        std::vector<AssetGuid> kept;
        for (const AssetGuid& guid : cook_set) {
            if (base.Contains("Content/" + database.Find(guid)->path)) {
                ++report.in_base;
            } else {
                kept.push_back(guid);
            }
        }
        cook_set = std::move(kept);
    }
    if (cook_set.empty()) return fail("Nothing to cook: none of the roots is an asset" + std::string(report.in_base ? " the base doesn't have" : ""));

    usize sources = 0;
    for (const AssetRecord* record : database.All()) {
        if (!record->IsSubAsset() && !record->missing) ++sources;
    }
    report.skipped = sources - cook_set.size();

    pak::PakWriter writer(options.compression);
    if (options.encryption_key) writer.SetEncryption(*options.encryption_key);
    const assets::ImporterRegistry importers = assets::ImporterRegistry::WithBuiltins();
    assets::DerivedDataCache cache(paths.intermediate / "DerivedDataCache");
    json manifest_assets = json::array();
    Cook2DChecks checks_2d;
    std::unordered_map<AssetGuid, StoredTextureExtent> texture_extents;
    std::vector<SpriteNameCheck> sprite_names;

    if (!settings.quality_presets.empty() && !FindQualityPreset(settings, settings.default_quality)) {
        report.warnings.push_back("The default quality '" + settings.default_quality + "' isn't a preset; the game starts on '" +
                                  settings.quality_presets.front().name + "'");
    }

    for (usize index = 0; index < cook_set.size(); ++index) {
        const AssetGuid& guid = cook_set[index];
        const AssetRecord& record = *database.Find(guid);
        if (cancelled()) return fail("Cancelled");
        progress(0.05f + 0.85f * static_cast<f32>(index) / static_cast<f32>(cook_set.size()), "Cooking " + record.path);
        CookedAsset cooked;
        cooked.guid = guid;
        cooked.path = record.path;
        cooked.importer = record.importer;
        cooked.reason = reasons[guid];

        std::vector<u8> bytes;
        if (!fs::ReadFileBytes(database.SourcePath(guid).string(), bytes)) {
            return fail("Can't read " + record.path);
        }
        if (const std::string problem = Check2DReference(record, bytes, database, checks_2d); !problem.empty())
            report.warnings.push_back(record.path + ": " + problem);
        if (record.importer == "Sound") {
            const std::string problem = CheckSoundHeader(record.path, bytes);
            if (!problem.empty()) report.warnings.push_back(record.path + ": " + problem + "; the game can't play it");
        }
        if (record.importer == "Scene" || record.importer == "Prefab") {
            json document = json::parse(bytes.begin(), bytes.end(), nullptr, false);
            if (document.is_discarded()) {
                report.warnings.push_back(record.path + " isn't valid JSON; cooked as it is");
            } else {
                report.stripped_fields += StripEditorOnly(document);
                if (record.importer == "Scene" && document.is_object() && document.value("$type", json{}) == "Scene")
                    CollectSpriteNameChecks(document, record.path, sprite_names);
                const std::string text = document.dump(); // minified
                bytes.assign(text.begin(), text.end());
            }
        }
        cooked.bytes = bytes.size();
        report.original_bytes += bytes.size();
        // A texture's source goes in after it is cooked, and only if there is no cooked copy to stand in for it (strip_source_textures).
        // A Radiance .hdr (a sky's environment) is not block-compressed: an 8-bit copy can't stand in for its range, so its source
        // always goes in, as it is.
        const bool hdr_texture = record.importer == "Texture" && assets::IsHdrImage(bytes);
        const bool defer_source = options.strip_source_textures && options.cook_textures && record.importer == "Texture" && !hdr_texture;
        if (!defer_source) writer.Add("Content/" + record.path, bytes);
        if (!options.cook_textures && record.importer == "Texture" && !hdr_texture) {
            if (const auto extent = ProbeSourceExtent(bytes)) texture_extents.emplace(guid, *extent);
        }

        // A .gltf's buffers and images that aren't assets themselves.
        if (record.importer == "Model") {
            for (const assets::GltfFileReference& ref : assets::GltfFileReferences(paths.content, record.path)) {
                if (ref.path.empty()) {
                    report.warnings.push_back(record.path + " refers to " + ref.uri + ", outside the content folder");
                } else if (!database.FindByPath(ref.path)) {
                    extra.insert(ref.path);
                }
            }
        }

        json sub_assets = json::array();
        if (options.include_imported && importers.Find(record.importer)) {
            const assets::ImportOutput output = assets::ImportAsset(database, guid, importers, cache, options.platform);
            if (output.ok) ++(output.from_cache ? report.import_cache_hits : report.import_cache_misses);
            for (const std::string& warning : output.warnings) {
                report.warnings.push_back(record.path + ": " + warning);
            }
            if (output.ok) {
                cooked.imported = true;
                writer.Add("Imported/" + assets::ToString(guid) + ".bin", output.data);
                report.original_bytes += output.data.size();
                for (const assets::SubAssetOutput& sub : output.sub_assets) {
                    writer.Add("Imported/" + assets::ToString(sub.guid) + ".bin", sub.data);
                    report.original_bytes += sub.data.size();
                    sub_assets.push_back({{"guid", assets::ToString(sub.guid)}, {"key", sub.key}, {"importer", sub.importer}});
                    if (options.cook_meshes && sub.importer == "Mesh") {
                        // LODs and meshlets are a pure function of the imported mesh and the settings, and they are most of a warm
                        // cook's time when they are redone (docs/design/PERFORMANCE.md), so they go through the derived data cache.
                        MeshCookSettings mesh_settings;
                        mesh_settings.build_hlod = options.cook_hlod;
                        mesh_settings.build_clusters = options.cook_clusters;
                        const std::string key = assets::DerivedDataCache::MakeKey(
                            "CookedMesh", kMeshCookCacheVersion,
                            std::string_view(reinterpret_cast<const char*>(sub.data.data()), sub.data.size()),
                            MeshCookSettingsKey(mesh_settings), options.platform);
                        std::optional<std::vector<u8>> cached = cache.Get(key);
                        CookedMesh cooked_mesh;
                        std::vector<u8> amesh;
                        if (cached && LoadAmesh(*cached, cooked_mesh)) {
                            ++report.mesh_cache_hits;
                            amesh = std::move(*cached);
                        } else {
                            ++report.mesh_cache_misses;
                            assets::MeshData mesh_data;
                            std::string mesh_error;
                            if (!assets::DecodeMeshData(sub.data, mesh_data) ||
                                !CookMesh(mesh_data, mesh_settings, cooked_mesh, &mesh_error)) {
                                report.warnings.push_back(record.path + " (" + sub.key + "): can't cook mesh" +
                                                          (mesh_error.empty() ? "" : ": " + mesh_error));
                            } else {
                                // cooked_mesh.warnings (skinned primitives) stay out of the report so strict_validation projects keep cooking.
                                amesh = SaveAmesh(cooked_mesh);
                                if (!cache.Put(key, amesh)) report.warnings.push_back("Can't cache cooked mesh " + record.path + " (" + sub.key + ")");
                            }
                        }
                        if (!amesh.empty()) {
                            writer.Add("Cooked/" + assets::ToString(sub.guid) + ".amesh", amesh);
                            report.original_bytes += amesh.size();
                        }
                    }
                }
            } else {
                report.warnings.push_back("Importing " + record.path + " failed: " + output.error);
            }
        }

        // Textures: the GPU-ready form.
        std::string cooked_format;
        if (options.cook_textures && record.importer == "Texture" && !hdr_texture) {
            assets::AssetMeta meta;
            json settings_json = json::object();
            if (assets::LoadAssetMeta(database.MetaPath(guid), meta)) settings_json = meta.settings;
            TextureCookSettings tex;
            tex.quality = options.texture_quality;
            tex.target = options.texture_target;
            const auto bool_setting = [&](const char* name, bool fallback) {
                const auto it = settings_json.find(name);
                if (it == settings_json.end()) return fallback;
                if (it->is_boolean()) return it->get<bool>();
                report.warnings.push_back(record.path + ": setting '" + name + "' must be a boolean; using the default");
                return fallback;
            };
            tex.normal_map = bool_setting("normal_map", false);
            tex.srgb = bool_setting("srgb", !tex.normal_map);
            tex.mips = bool_setting("mips", true);
            std::string format = "auto";
            if (const auto it = settings_json.find("cook_format"); it != settings_json.end()) {
                if (it->is_string()) format = it->get<std::string>();
                else report.warnings.push_back(record.path + ": setting 'cook_format' must be a string; using auto");
            }
            if (format != "auto") {
                if (ParseTextureFormat(format, tex.format)) {
                    tex.auto_format = false;
                } else {
                    report.warnings.push_back(record.path + ": unknown cook_format '" + format + "', using auto");
                }
            }
            const json texture_settings = {{"quality", tex.quality},
                                           {"target", TextureTargetName(tex.target)},
                                           {"auto_format", tex.auto_format},
                                           {"format", TextureFormatName(tex.format)},
                                           {"mips", tex.mips},
                                           {"srgb", tex.srgb},
                                           {"normal_map", tex.normal_map}};
            const std::string key = assets::DerivedDataCache::MakeKey(
                "CookedTexture", 1, record.source_hash, texture_settings.dump(), options.platform);
            std::optional<std::vector<u8>> cached = cache.Get(key);
            CookedTexture cooked_texture;
            const bool cache_hit = cached && LoadAtex(*cached, cooked_texture);
            std::vector<u8> atex;
            if (cache_hit) {
                ++report.texture_cache_hits;
                atex = std::move(*cached);
            } else {
                ++report.texture_cache_misses;
                assets::ImageData image;
                if (assets::DecodeImageFile(database.SourcePath(guid).string(), image)) {
                    cooked_texture = CookTexture(image.pixels, image.width, image.height, tex);
                    atex = SaveAtex(cooked_texture);
                    if (!cache.Put(key, atex)) report.warnings.push_back("Can't cache cooked texture " + record.path);
                } else {
                    report.warnings.push_back("Can't decode " + record.path + " to cook it");
                }
            }
            if (atex.empty() && defer_source) writer.Add("Content/" + record.path, bytes);
            if (!atex.empty()) {
                texture_extents.emplace(guid, StoredTextureExtent{cooked_texture.width, cooked_texture.height, true});
                cooked.cooked = "Cooked/" + assets::ToString(guid) + ".atex";
                cooked.cooked_bytes = atex.size();
                cooked_format = TextureFormatName(cooked_texture.format);
                writer.Add(cooked.cooked, atex);
                report.original_bytes += atex.size();
            }
        }

        // A sky's .hdr: its prefiltered environment, as the player would build it at rotation 0 (assets/environment.h).
        if (options.cook_environments && hdr_texture) {
            const assets::PrefilterSettings environment_settings;
            const json settings_json = {{"max_width", environment_settings.max_width},
                                        {"smallest_width", environment_settings.smallest_width},
                                        {"samples", environment_settings.samples}};
            const std::string key = assets::DerivedDataCache::MakeKey(
                "CookedEnvironment", assets::kEnvironmentFormatVersion, record.source_hash, settings_json.dump(), options.platform);
            std::optional<std::vector<u8>> cached = cache.Get(key);
            assets::PrefilteredEnvironment checked;
            std::vector<u8> aenv;
            if (cached && assets::LoadEnvironment(*cached, checked)) {
                ++report.environment_cache_hits;
                aenv = std::move(*cached);
            } else {
                assets::HdrImageData image;
                if (assets::DecodeHdrImageFromMemory(bytes, image)) {
                    const assets::EnvironmentImage environment = assets::MakeEnvironment(image.width, image.height, image.rgb, 0.0f);
                    aenv = assets::SaveEnvironment(assets::PrefilterEnvironment(environment, environment_settings), environment_settings);
                    if (aenv.empty()) report.warnings.push_back("Can't prefilter " + record.path + " as an environment");
                    else if (!cache.Put(key, aenv)) report.warnings.push_back("Can't cache cooked environment " + record.path);
                }
            }
            if (!aenv.empty()) {
                cooked.cooked = "Cooked/" + assets::ToString(guid) + ".aenv";
                cooked.cooked_bytes = aenv.size();
                cooked_format = "aenv" + std::to_string(assets::kEnvironmentFormatVersion);
                writer.Add(cooked.cooked, aenv);
                report.original_bytes += aenv.size();
            }
        }

        json deps = json::array();
        for (const AssetGuid& d : record.dependencies) deps.push_back(assets::ToString(d));
        manifest_assets.push_back({{"guid", assets::ToString(guid)},
                                   {"path", record.path},
                                   {"importer", record.importer},
                                   {"dependencies", std::move(deps)},
                                   {"imported", cooked.imported},
                                   {"cooked", cooked.cooked},
                                   {"cooked_format", cooked_format},
                                   {"sub_assets", std::move(sub_assets)}});
        report.assets.push_back(std::move(cooked));
    }

    for (const std::string& path : extra) {
        std::vector<u8> bytes;
        if (!fs::ReadFileBytes((paths.content / path).string(), bytes)) {
            report.warnings.push_back("Can't read " + path + ", which has to be in the package");
            continue;
        }
        writer.Add("Content/" + path, bytes);
        report.original_bytes += bytes.size();
        report.extra_files.push_back(path);
    }

    if (!dlc) {
        for (const auto& [dir, mount] : plugins.ContentMounts()) {
            const usize added = writer.AddDirectory(dir.string(), "Content/" + mount.substr(0, mount.size() - 1));
            if (added == 0) report.warnings.push_back("The plugin content folder " + dir.string() + " is empty");
        }
    }
    for (const auto& sheet : checks_2d.extents) {
        const auto it = texture_extents.find(sheet.texture);
        if (it == texture_extents.end()) continue; // No comparable texture in this archive.
        const auto [width, height, cooked] = it->second;
        if (width != sheet.width || height != sheet.height) {
            const std::string image = cooked ? sheet.texture_path + " cooks to " :
                                              "the packaged source " + sheet.texture_path + " is ";
            report.warnings.push_back(sheet.sheet_path + ": expects a " + std::to_string(sheet.width) + "x" +
                std::to_string(sheet.height) + " texture, but " + image + std::to_string(width) + "x" + std::to_string(height));
        }
    }
    for (const auto& cell : checks_2d.map_cells) {
        const auto grid = checks_2d.tileset_grids.find(cell.tileset);
        if (grid == checks_2d.tileset_grids.end() || cell.tile < grid->second) continue;
        report.warnings.push_back(cell.map + ": layer " + std::to_string(cell.layer) + " cell (" +
            std::to_string(cell.x) + ", " + std::to_string(cell.y) + ") uses tile index " + std::to_string(cell.tile) +
            " outside the " + std::to_string(grid->second) + "-tile grid in " + cell.set);
    }
    for (const auto& cell : checks_2d.map_rules) {
        const auto rules = checks_2d.tileset_rule_counts.find(cell.tileset);
        if (rules == checks_2d.tileset_rule_counts.end() || cell.tile < rules->second) continue;
        report.warnings.push_back(cell.map + ": layer " + std::to_string(cell.layer) + " cell (" +
            std::to_string(cell.x) + ", " + std::to_string(cell.y) + ") uses missing autotile rule " +
            std::to_string(cell.tile) + " in " + cell.set);
    }
    for (const auto& sprite : sprite_names) {
        const auto atlas = checks_2d.atlases.find(sprite.atlas);
        // An absent atlas (for example in a patch base) has no comparable names in this cook.
        if (atlas == checks_2d.atlases.end()) continue;
        const bool animated = sprite.kind == SpriteNameKind::Clip;
        const auto& names = animated ? atlas->second.clips : atlas->second.frames;
        if (!names.contains(sprite.name))
            report.warnings.push_back(sprite.scene + (animated ? ": Sprite Animator " : ": Sprite ") + sprite.entity +
                                      (animated ? " clip '" : " frame '") + sprite.name + "' is missing from " + atlas->second.path);
    }
    if (options.strict_validation && !report.warnings.empty()) {
        return fail("Cook validation failed with " + std::to_string(report.warnings.size()) + " warning(s); first: " +
                    report.warnings.front());
    }
    json files = json::array();
    for (const std::string& path : extra) files.push_back(path);
    json presets = json::array();
    for (const QualityPreset& p : settings.quality_presets) presets.push_back(reflect::ToJson(p));
    if (cancelled()) return fail("Cancelled");
    progress(0.92f, "Writing " + options.pak_name + ".apak");
    const json manifest = {
        {"$type", "CookManifest"},
        {"$version", 1},
        {"project", settings.name},
        {"game_version", settings.version},
        {"configuration", ConfigurationName(options.configuration)},
        {"startup_scene", settings.startup_scene},
        {"engine_version", kEngineVersion},
        {"fixed_timestep_hz", settings.fixed_timestep_hz},
        {"gravity", {settings.gravity.x, settings.gravity.y, settings.gravity.z}},
        {"layers", settings.layers},
        {"collision_matrix", settings.collision_matrix},
        {"window",
         {{"title", settings.window_title.empty() ? settings.name : settings.window_title},
          {"width", settings.window_width},
          {"height", settings.window_height},
          {"vsync", settings.vsync}}},
        {"quality_presets", std::move(presets)},
        {"default_quality", settings.default_quality},
        {"plugins", report.plugins},
        {"modules", report.modules},
        {"assets", std::move(manifest_assets)},
        {"files", std::move(files)},
    };
    const int indent = options.configuration == BuildConfiguration::Shipping ? -1 : 2;
    if (dlc) {
        const json dlc_manifest = {{"$type", "DlcManifest"},
                                   {"$version", 1},
                                   {"name", options.dlc_name},
                                   {"project", settings.name},
                                   {"assets", manifest["assets"]},
                                   {"files", manifest["files"]}};
        writer.Add("DLC/" + options.dlc_name + ".json", dlc_manifest.dump(indent));
    } else {
        writer.Add("Manifest.json", manifest.dump(indent));
    }

    std::error_code ec;
    stdfs::create_directories(options.output_dir, ec);
    if (ec) return fail("Can't create " + options.output_dir.string() + ": " + ec.message());
    report.pak_file = options.output_dir / (options.pak_name + ".apak");
    if (!options.patch_base.empty()) {
        // Only what differs from the earlier archive.
        pak::PakReader base, full;
        if (!base.Open(options.patch_base.string(), &error, keys)) return fail("Can't open the patch base: " + error);
        if (!full.OpenMemory(writer.Build(), &error, keys)) return fail(error);
        pak::PakWriter patch(options.compression);
        if (options.encryption_key) patch.SetEncryption(*options.encryption_key);
        report.patch = pak::MakePatch(base, full, patch);
        report.is_patch = true;
        if (!patch.Write(report.pak_file.string(), &error)) return fail(error);
    } else if (!writer.Write(report.pak_file.string(), &error)) {
        return fail(error);
    }
    report.pak_bytes = stdfs::file_size(report.pak_file, ec);
    report.manifest_file = options.output_dir / "CookManifest.json";
    const std::string text = manifest.dump(2);
    if (!fs::WriteFileBytes(report.manifest_file.string(), text.data(), text.size())) {
        return fail("Can't write " + report.manifest_file.string());
    }
    report.ok = true;
    progress(1.0f, "Done");
    AETHER_LOG_INFO("Cook", "Cooked %zu assets (%zu skipped) into %s: %llu bytes -> %llu bytes",
                    report.assets.size(), report.skipped, report.pak_file.string().c_str(),
                    static_cast<unsigned long long>(report.original_bytes),
                    static_cast<unsigned long long>(report.pak_bytes));
    return report;
}

} // namespace aether::cook
