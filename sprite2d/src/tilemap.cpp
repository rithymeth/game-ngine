#include "aether/sprite2d/tilemap.h"
#include "aether/assets/tilemap_format.h"
#include "aether/assets/tileset_format.h"
#include "aether/core/json_util.h"

#include "aether/platform/filesystem.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <fstream>
#include <limits>

namespace aether::sprite2d {

namespace {
constexpr int kTilesetFormatVersion = 1;
using assets::kTilemapFormatVersion;
using assets::kMaxTilemapCells;

bool ReadUnsigned(const nlohmann::json& value, u32& out, u32 maximum = std::numeric_limits<u32>::max()) {
    if (!value.is_number_integer() ||
        (!value.is_number_unsigned() && value.get<i64>() < 0)) return false;
    const u64 n = value.get<u64>();
    if (n > maximum) return false;
    out = static_cast<u32>(n);
    return true;
}

bool ReadSigned(const nlohmann::json& value, i32& out) {
    if (const auto* n = value.get_ptr<const nlohmann::json::number_integer_t*>()) {
        if (*n < std::numeric_limits<i32>::min() || *n > std::numeric_limits<i32>::max()) return false;
        out = static_cast<i32>(*n);
        return true;
    }
    if (const auto* n = value.get_ptr<const nlohmann::json::number_unsigned_t*>()) {
        if (*n > static_cast<u64>(std::numeric_limits<i32>::max())) return false;
        out = static_cast<i32>(*n);
        return true;
    }
    return false;
}

std::string LayerCellCountError(const TileLayer& layer, usize expected) {
    return "layer '" + layer.name + "' has " + std::to_string(layer.cells.size()) + " cells, not " +
           std::to_string(expected);
}
} // namespace

u32 Tileset::Columns() const {
    const u64 margins = static_cast<u64>(margin) * 2;
    if (tile_width == 0 || texture_width < margins) return 0;
    const u64 usable = static_cast<u64>(texture_width) - margins;
    const u64 stride = static_cast<u64>(tile_width) + spacing;
    return static_cast<u32>((usable + spacing) / stride);
}
u32 Tileset::Rows() const {
    const u64 margins = static_cast<u64>(margin) * 2;
    if (tile_height == 0 || texture_height < margins) return 0;
    const u64 usable = static_cast<u64>(texture_height) - margins;
    const u64 stride = static_cast<u64>(tile_height) + spacing;
    return static_cast<u32>((usable + spacing) / stride);
}

u32 Tileset::TileCount() const {
    const u64 count = static_cast<u64>(Columns()) * Rows();
    // Tile ids are signed 32-bit values, so higher indices cannot be addressed.
    return static_cast<u32>(std::min<u64>(count, static_cast<u64>(std::numeric_limits<i32>::max()) + 1));
}

bool Tileset::Uv(i32 tile, f32 out[4]) const {
    if (!out || tile < 0 || tile_height == 0) return false;
    const u32 columns = Columns();
    if (columns == 0) return false;
    const u32 col = static_cast<u32>(tile) % columns;
    const u32 row = static_cast<u32>(tile) / columns;
    const u64 x = static_cast<u64>(margin) + static_cast<u64>(col) * (static_cast<u64>(tile_width) + spacing);
    const u64 y = static_cast<u64>(margin) + static_cast<u64>(row) * (static_cast<u64>(tile_height) + spacing);
    const u64 right = x + tile_width;
    const u64 bottom = y + tile_height;
    // Columns() guarantees the right margin fits. Check the bottom
    // margin directly instead of dividing again to compute the row count.
    if (bottom + margin > texture_height) return false;
    out[0] = static_cast<f32>(x) / static_cast<f32>(texture_width);
    out[1] = static_cast<f32>(y) / static_cast<f32>(texture_height);
    out[2] = static_cast<f32>(right) / static_cast<f32>(texture_width);
    out[3] = static_cast<f32>(bottom) / static_cast<f32>(texture_height);
    return true;
}

void Tileset::SetSolid(i32 tile, bool value) {
    if (tile < 0) return;
    const auto index = static_cast<usize>(tile);
    if (value) {
        if (index >= solid.size()) solid.resize(index + 1, 0);
        solid[index] = 1;
    } else if (index < solid.size()) {
        solid[index] = 0;
        // Missing entries already mean non-solid. Match the representation
        // obtained after loading, including an empty table after the last clear.
        while (!solid.empty() && solid.back() == 0) solid.pop_back();
    }
}

usize Tileset::AddAutotile(const std::string& name, const std::array<i32, 16>& tiles) {
    Autotile a;
    a.name = name;
    a.tiles = tiles;
    autotiles.push_back(std::move(a));
    return autotiles.size() - 1;
}

namespace {

bool ReadJsonFile(const std::filesystem::path& file, nlohmann::json& out, std::string* error) {
    std::string text;
    if (!fs::ReadFileText(file.string(), text)) {
        if (error) *error = "Couldn't read " + file.string();
        return false;
    }
    out = nlohmann::json::parse(text, nullptr, false);
    if (out.is_discarded()) {
        if (error) *error = file.string() + " isn't valid JSON";
        return false;
    }
    return true;
}

bool WriteJsonText(const std::filesystem::path& file, const std::string& text, std::string* error) {
    if (!fs::WriteFileAtomic(file.string(), text.data(), text.size())) {
        if (error) *error = "Couldn't write " + file.string();
        return false;
    }
    return true;
}

} // namespace

nlohmann::json TilesetToJson(const Tileset& t) {
    nlohmann::json autotiles = nlohmann::json::array();
    for (const Autotile& a : t.autotiles) autotiles.push_back({{"name", a.name}, {"tiles", a.tiles}});
    nlohmann::json solid = nlohmann::json::array();
    for (usize i = 0; i < t.solid.size(); ++i) {
        if (t.solid[i]) solid.push_back(i);
    }
    return {{"$type", "Tileset"},
            {"$version", kTilesetFormatVersion},
            {"texture", assets::ToString(t.texture)},
            {"texture_size", {t.texture_width, t.texture_height}},
            {"tile_size", {t.tile_width, t.tile_height}},
            {"margin", t.margin},
            {"spacing", t.spacing},
            {"solid", solid},
            {"autotiles", autotiles}};
}

namespace {
bool TilesetFromJsonImpl(const nlohmann::json& data, Tileset& out, std::string* error) {
    const auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return false;
    };
    if (!data.is_object() || JsonString(data, "$type") != "Tileset") return fail("not a tileset");
    if (JsonVersion(data) > kTilesetFormatVersion) return fail("saved by a newer version of the engine");
    Tileset t;
    const std::string texture = data.value("texture", "");
    if (!texture.empty() && !assets::ParseAssetGuid(texture, t.texture)) return fail("bad texture GUID");
    const auto pair = [&](const char* key, u32& width, u32& height) {
        const auto value = data.find(key);
        return value == data.end() || (value->is_array() && value->size() == 2 &&
                                      ReadUnsigned((*value)[0], width) && ReadUnsigned((*value)[1], height));
    };
    if (!pair("texture_size", t.texture_width, t.texture_height))
        return fail("'texture_size' needs two non-negative whole numbers in range");
    if (!pair("tile_size", t.tile_width, t.tile_height))
        return fail("'tile_size' needs two non-negative whole numbers in range");
    if (t.tile_width == 0 || t.tile_height == 0) return fail("the tile size is zero");
    if (const auto margin = data.find("margin"); margin != data.end() && !ReadUnsigned(*margin, t.margin))
        return fail("'margin' needs a non-negative whole number in range");
    if (const auto spacing = data.find("spacing"); spacing != data.end() && !ReadUnsigned(*spacing, t.spacing))
        return fail("'spacing' needs a non-negative whole number in range");
    for (const nlohmann::json& s : data.value("solid", nlohmann::json::array())) {
        i32 tile = 0;
        if (!ReadSigned(s, tile)) return fail("solid tile indices need whole numbers in range");
        if (tile >= assets::kTilesetSolidIdLimit) return fail("a solid tile index is too large");
        t.SetSolid(tile, true);
    }
    for (const nlohmann::json& a : data.value("autotiles", nlohmann::json::array())) {
        Autotile at;
        at.name = a.value("name", "");
        if (!a.contains("tiles") || !a["tiles"].is_array() || a["tiles"].size() != 16) {
            return fail("autotile '" + at.name + "' needs 16 tiles");
        }
        for (usize i = 0; i < at.tiles.size(); ++i) {
            if (!ReadSigned(a["tiles"][i], at.tiles[i]))
                return fail("autotile '" + at.name + "' mask " + std::to_string(i) + " needs a whole tile number in range");
        }
        t.autotiles.push_back(std::move(at));
    }
    out = std::move(t);
    return true;
}
} // namespace

bool TilesetFromJson(const nlohmann::json& data, Tileset& out, std::string* error) {
    return GuardJsonLoader(error, "tileset", [&] { return TilesetFromJsonImpl(data, out, error); });
}

bool LoadTileset(const std::filesystem::path& file, Tileset& out, std::string* error) {
    nlohmann::json data;
    return ReadJsonFile(file, data, error) && TilesetFromJson(data, out, error);
}
bool SaveTileset(const std::filesystem::path& file, const Tileset& t, std::string* error) {
    if (t.solid.size() > assets::kTilesetSolidIdLimit) {
        const auto invalid = std::find_if(t.solid.begin() + assets::kTilesetSolidIdLimit, t.solid.end(),
                                          [](u8 flag) { return flag != 0; });
        if (invalid != t.solid.end()) {
            if (error) *error = "Couldn't write " + file.string() + ": solid tile index " +
                                std::to_string(invalid - t.solid.begin()) + " exceeds the tileset format limit";
            return false;
        }
    }
    try {
        return WriteJsonText(file, TilesetToJson(t).dump(2), error);
    } catch (const nlohmann::json::type_error&) {
        if (error) *error = "Couldn't write " + file.string() + ": tileset text is not valid UTF-8";
        return false;
    }
}

void TilemapData::Resize(u32 new_width, u32 new_height) {
    const u32 overlap_width = std::min(width, new_width);
    const u32 overlap_height = std::min(height, new_height);
    for (TileLayer& layer : layers) {
        std::vector<i32> cells(static_cast<usize>(new_width) * new_height, kEmpty);
        for (u32 y = 0; overlap_width != 0 && y < overlap_height; ++y) {
            const u64 source = static_cast<u64>(y) * width;
            if (source >= layer.cells.size()) break;
            // Public layers can be truncated; copy the available prefix of that row only.
            const usize count = std::min<usize>(overlap_width, layer.cells.size() - static_cast<usize>(source));
            std::copy_n(layer.cells.data() + static_cast<usize>(source), count,
                        cells.data() + static_cast<usize>(y) * new_width);
        }
        layer.cells = std::move(cells);
    }
    width = new_width;
    height = new_height;
}

usize TilemapData::AddLayer(const std::string& name) {
    TileLayer layer;
    layer.name = name;
    layer.cells.assign(static_cast<usize>(width) * height, kEmpty);
    layers.push_back(std::move(layer));
    return layers.size() - 1;
}

i32 TilemapData::Get(usize layer, i32 x, i32 y) const {
    if (layer >= layers.size() || !InBounds(x, y)) return kEmpty;
    const u64 index = static_cast<u64>(y) * width + static_cast<u32>(x);
    if (index >= layers[layer].cells.size()) return kEmpty;
    return layers[layer].cells[static_cast<usize>(index)];
}

bool TilemapData::Set(usize layer, i32 x, i32 y, i32 cell) {
    if (layer >= layers.size() || !InBounds(x, y)) return false;
    const u64 index = static_cast<u64>(y) * width + static_cast<u32>(x);
    if (index >= layers[layer].cells.size()) return false;
    layers[layer].cells[static_cast<usize>(index)] = cell;
    return true;
}

usize TilemapData::Fill(usize layer, i32 x0, i32 y0, i32 x1, i32 y1, i32 cell) {
    if (layer >= layers.size() || width == 0 || height == 0 ||
        static_cast<u64>(layers[layer].cells.size()) < static_cast<u64>(width) * height) return 0;
    const i64 left = std::max<i64>(std::min(x0, x1), 0);
    const i64 right = std::min<i64>(std::max(x0, x1), static_cast<i64>(width) - 1);
    const i64 bottom = std::max<i64>(std::min(y0, y1), 0);
    const i64 top = std::min<i64>(std::max(y0, y1), static_cast<i64>(height) - 1);
    if (left > right || bottom > top) return 0;
    const usize span = static_cast<usize>(right - left + 1);
    const usize rows = static_cast<usize>(top - bottom + 1);
    i32* const first = layers[layer].cells.data() + static_cast<usize>(bottom) * width + static_cast<usize>(left);
    if (span == width) {
        std::fill_n(first, span * rows, cell);
    } else {
        for (usize row = 0; row < rows; ++row) std::fill_n(first + row * width, span, cell);
    }
    return span * rows;
}

nlohmann::json TilemapToJson(const TilemapData& m) {
    nlohmann::json layers = nlohmann::json::array();
    for (const TileLayer& l : m.layers) {
        layers.push_back({{"name", l.name}, {"collides", l.collides}, {"cells", l.cells}});
    }
    return {{"$type", "Tilemap"}, {"$version", kTilemapFormatVersion}, {"tileset", assets::ToString(m.tileset)},
            {"size", {m.width, m.height}}, {"layers", layers}};
}

namespace {
using TileCells = std::vector<std::vector<i32>>;

bool TilemapFromJsonImpl(const nlohmann::json& data, TilemapData& out, std::string* error,
                         TileCells* file_cells = nullptr) {
    const auto fail = [&](const std::string& why) {
        if (error) *error = why;
        return false;
    };
    if (!data.is_object() || JsonString(data, "$type") != "Tilemap") return fail("not a tilemap");
    if (JsonVersion(data) > kTilemapFormatVersion) return fail("saved by a newer version of the engine");
    TilemapData m;
    const std::string tileset = data.value("tileset", "");
    if (!tileset.empty() && !assets::ParseAssetGuid(tileset, m.tileset)) return fail("bad tileset GUID");
    if (!data.contains("size") || !data["size"].is_array() || data["size"].size() != 2) return fail("no size");
    if (!ReadUnsigned(data["size"][0], m.width, kMaxTilemapCells) ||
        !ReadUnsigned(data["size"][1], m.height, kMaxTilemapCells))
        return fail("tilemap size needs two non-negative whole numbers in range");
    if (static_cast<u64>(m.width) * m.height > kMaxTilemapCells) return fail("the map is too large");
    for (const nlohmann::json& l : data.value("layers", nlohmann::json::array())) {
        TileLayer layer;
        layer.name = l.value("name", "");
        layer.collides = l.value("collides", true);
        const auto cells = l.find("cells");
        if (file_cells && cells != l.end() && cells->is_array()) {
            layer.cells = std::move(file_cells->at(m.layers.size()));
        } else {
            layer.cells = l.value("cells", std::vector<i32>{});
        }
        const usize expected = static_cast<usize>(m.width) * m.height;
        if (layer.cells.size() != expected) return fail(LayerCellCountError(layer, expected));
        m.layers.push_back(std::move(layer));
    }
    out = std::move(m);
    return true;
}
// Keep ordinary metadata in the JSON tree, but put each v1 cell array directly
// in its final packed vector. The parser still validates the complete document.
class TilemapFileCells {
public:
    struct Legacy {};
    TileCells layers;
    bool exceeded_limit = false;
    bool projected = false;

    bool Parse(int depth, nlohmann::json::parse_event_t event, const nlohmann::json& value) {
        using Event = nlohmann::json::parse_event_t;
        if (depth == 4 && in_cells_) {
            i32 cell = 0;
            if (event != Event::value || !ReadSigned(value, cell)) throw Legacy{};
            auto& cells = layers.back();
            if (cells.size() >= kMaxTilemapCells) exceeded_limit = true;
            else cells.push_back(cell);
            return false; // Do not add the numeric node to the DOM.
        }
        if (depth == 1 && event == Event::key) {
            layers_key_ = value == "layers";
            if (layers_key_ && seen_layers_) throw Legacy{};
            seen_layers_ = seen_layers_ || layers_key_;
        } else if (depth == 1 && event == Event::array_start && layers_key_) {
            in_layers_ = projected = true;
        } else if (depth == 1 && event == Event::array_end) {
            in_layers_ = false;
        } else if (in_layers_ && depth == 2) {
            if (event == Event::array_start || event == Event::value) throw Legacy{};
            if (event == Event::object_start) {
                layers.emplace_back();
                cells_key_ = seen_cells_ = false;
            }
        } else if (in_layers_ && depth == 3 && event == Event::key) {
            cells_key_ = value == "cells";
            if (cells_key_ && seen_cells_) throw Legacy{};
            seen_cells_ = seen_cells_ || cells_key_;
        } else if (in_layers_ && depth == 3 && event == Event::array_start && cells_key_) {
            in_cells_ = true;
        } else if (in_layers_ && depth == 3 && event == Event::array_end) {
            in_cells_ = false;
        }
        return true;
    }

private:
    bool seen_layers_ = false, layers_key_ = false, in_layers_ = false;
    bool seen_cells_ = false, cells_key_ = false, in_cells_ = false;
};

template <typename Parse, typename InputOk>
bool LoadTilemapInput(Parse parse, InputOk input_ok, const std::string& source, TilemapData& out, std::string* error) {
    return GuardJsonLoader(error, "tilemap", [&] {
        const auto validate_json = [&](const nlohmann::json& data) {
            if (!data.is_discarded() && input_ok()) return true;
            if (error) *error = source + " isn't valid JSON";
            return false;
        };
        try {
            TilemapFileCells cells;
            const auto data = parse([&](int depth, nlohmann::json::parse_event_t event, nlohmann::json& value) {
                return cells.Parse(depth, event, value);
            });
            if (!validate_json(data)) return false;
            // A later duplicate can replace even an oversized array. Decide
            // only after parsing, so it still reaches the legacy last-wins path.
            if (cells.exceeded_limit) {
                if (error) *error = "the map is too large";
                return false;
            }
            return TilemapFromJsonImpl(data, out, error, cells.projected ? &cells.layers : nullptr);
        } catch (const TilemapFileCells::Legacy&) {
            const auto data = parse(nullptr);
            return validate_json(data) && TilemapFromJsonImpl(data, out, error);
        }
    });
}
} // namespace

bool TilemapFromJson(const nlohmann::json& data, TilemapData& out, std::string* error) {
    return GuardJsonLoader(error, "tilemap", [&] { return TilemapFromJsonImpl(data, out, error); });
}

bool TilemapFromBytes(std::span<const u8> bytes, TilemapData& out, std::string* error) {
    const auto parse = [&](nlohmann::json::parser_callback_t callback) {
        return nlohmann::json::parse(bytes.begin(), bytes.end(), std::move(callback), false);
    };
    return LoadTilemapInput(parse, [] { return true; }, "Tilemap content", out, error);
}

bool LoadTilemap(const std::filesystem::path& file, TilemapData& out, std::string* error) {
    std::ifstream stream(file, std::ios::binary);
    if (!stream) {
        if (error) *error = "Couldn't read " + file.string();
        return false;
    }
    const auto parse = [&](nlohmann::json::parser_callback_t callback) {
        if (!callback) {
            stream.clear();
            stream.seekg(0);
        }
        return nlohmann::json::parse(stream, std::move(callback), false);
    };
    return LoadTilemapInput(parse, [&] { return !stream.bad(); }, file.string(), out, error);
}
bool SaveTilemap(const std::filesystem::path& file, const TilemapData& m, std::string* error) {
    // Validate the same dimensions and layer lengths as the reader before
    // touching an existing destination or allocating the serialized text.
    if (m.width > kMaxTilemapCells || m.height > kMaxTilemapCells ||
        static_cast<u64>(m.width) * m.height > kMaxTilemapCells) {
        if (error) *error = "the map is too large";
        return false;
    }
    const usize expected = static_cast<usize>(m.width) * m.height;
    for (const TileLayer& layer : m.layers) {
        if (layer.cells.size() != expected) {
            if (error) *error = LayerCellCountError(layer, expected);
            return false;
        }
    }
    // Quote names first so bad text fails before building a large cell payload.
    std::vector<std::string> names;
    names.reserve(m.layers.size());
    for (usize i = 0; i < m.layers.size(); ++i) {
        try {
            names.push_back(nlohmann::json(m.layers[i].name).dump());
        } catch (const nlohmann::json::type_error&) {
            if (error) *error = "Couldn't write " + file.string() + ": the name of layer " +
                                std::to_string(i + 1) + " is not valid UTF-8";
            return false;
        }
    }
    namespace stdfs = std::filesystem;
    const auto fail_write = [&] {
        if (error) *error = "Couldn't write " + file.string();
        return false;
    };
    std::error_code ec;
    if (!file.parent_path().empty() && !stdfs::is_directory(file.parent_path(), ec)) {
        ec.clear();
        stdfs::create_directories(file.parent_path(), ec);
        if (ec) return fail_write();
    }
    auto temp = file;
    temp += ".tmp";
    const auto status = stdfs::symlink_status(temp, ec);
    if (status.type() != stdfs::file_type::not_found) {
        if (ec || !stdfs::is_regular_file(status)) return fail_write();
        // Never truncate a staging file that also names another file's data.
        if (stdfs::hard_link_count(temp, ec) != 1 || ec) {
            if (error) *error = "Couldn't write " + file.string() + ": the staging file may be shared";
            return false;
        }
    }
    std::ofstream stream(temp, std::ios::binary | std::ios::trunc);
    if (!stream) return fail_write();
    struct RemoveStaging {
        stdfs::path& path;
        std::ofstream& stream;
        ~RemoveStaging() {
            if (path.empty()) return;
            if (stream.is_open()) stream.close();
            std::error_code ignored;
            stdfs::remove(path, ignored);
        }
    } cleanup{temp, stream};

    // Flush bounded chunks to a sibling file. The complete v1 payload is
    // published only after the stream has closed successfully.
    constexpr usize chunk_size = 64u * 1024u;
    std::string text;
    text.reserve(chunk_size + 512); // Room for one additional line.
    const auto flush = [&] {
        if (text.size() > static_cast<usize>(std::numeric_limits<std::streamsize>::max())) return false;
        stream.write(text.data(), static_cast<std::streamsize>(text.size()));
        text.clear();
        return stream.good();
    };
    text = "{\n  \"$type\": \"Tilemap\",\n  \"$version\": ";
    text += std::to_string(kTilemapFormatVersion);
    text += ",\n  \"tileset\": ";
    text += nlohmann::json(assets::ToString(m.tileset)).dump();
    text += ",\n  \"size\": [" + std::to_string(m.width) + ", " + std::to_string(m.height) + "],\n  \"layers\": [";
    constexpr usize cells_per_line = 32;
    for (usize index = 0; index < m.layers.size(); ++index) {
        const TileLayer& layer = m.layers[index];
        if (index != 0) text += ',';
        text += "\n    {\n      \"name\": ";
        text += names[index];
        text += layer.collides ? ",\n      \"collides\": true" : ",\n      \"collides\": false";
        text += ",\n      \"cells\": [";
        for (usize first = 0; first < layer.cells.size();) {
            if (first != 0) text += ',';
            if (text.size() >= chunk_size && !flush()) return fail_write();
            text += "\n        ";
            const usize count = std::min(cells_per_line, layer.cells.size() - first);
            // Each signed i32 needs at most 11 characters and a comma.
            // Append the formatted line once, leaving its final comma out.
            char line[cells_per_line * 12];
            char* out = line;
            const i32* const cells = layer.cells.data() + first;
            for (usize i = 0; i < count; ++i) {
                out = std::to_chars(out, line + sizeof(line), cells[i]).ptr;
                *out++ = ',';
            }
            text.append(line, out - 1);
            first += count;
        }
        if (!layer.cells.empty()) text += "\n      ";
        text += "]\n    }";
        if (text.size() >= chunk_size && !flush()) return fail_write();
    }
    if (!m.layers.empty()) text += "\n  ";
    text += "]\n}";

    if (!flush()) return fail_write();
    stream.close(); // Some write failures first surface here.
    if (!stream.good()) return fail_write();
    ec.clear();
    stdfs::rename(temp, file, ec);
    if (ec) return fail_write();
    temp.clear();
    return true;
}

namespace {
u8 NeighbourMaskForCell(const TilemapData& map, usize layer, i32 x, i32 y, i32 self) {
    // A nonempty center came from Get, so it is in bounds and stored.
    const auto& cells = map.layers[layer].cells;
    const u64 index = static_cast<u64>(y) * map.width + static_cast<u32>(x);
    const u64 north = index + map.width;
    const u64 east = index + 1;
    u8 mask = 0;
    if (y < std::numeric_limits<i32>::max() && static_cast<u32>(y) + 1 < map.height &&
        north < cells.size() && cells[static_cast<usize>(north)] == self) mask |= kNorth;
    if (x < std::numeric_limits<i32>::max() && static_cast<u32>(x) + 1 < map.width &&
        east < cells.size() && cells[static_cast<usize>(east)] == self) mask |= kEast;
    if (y > 0 && cells[static_cast<usize>(index - map.width)] == self) mask |= kSouth;
    if (x > 0 && cells[static_cast<usize>(index - 1)] == self) mask |= kWest;
    return mask;
}

// Keep neighbour work off the plain-tile path.
AETHER_NOINLINE i32 ResolveAutotile(const TilemapData& map, const Tileset& tileset, usize layer, i32 x, i32 y, i32 cell) {
    const usize index = AutotileIndex(cell);
    if (index >= tileset.autotiles.size()) return kEmpty;
    return tileset.autotiles[index].tiles[NeighbourMaskForCell(map, layer, x, y, cell)];
}
} // namespace

u8 NeighbourMask(const TilemapData& map, usize layer, i32 x, i32 y) {
    const i32 self = map.Get(layer, x, y);
    return self == kEmpty ? 0 : NeighbourMaskForCell(map, layer, x, y, self);
}

i32 ResolveTile(const TilemapData& map, const Tileset& tileset, usize layer, i32 x, i32 y) {
    const i32 cell = map.Get(layer, x, y);
    return IsAutotileCell(cell) ? ResolveAutotile(map, tileset, layer, x, y, cell) : cell;
}

bool IsSolidAt(const TilemapData& map, const Tileset& tileset, i32 x, i32 y) {
    for (usize l = 0; l < map.layers.size(); ++l) {
        if (map.layers[l].collides && tileset.IsSolid(ResolveTile(map, tileset, l, x, y))) return true;
    }
    return false;
}

void LocalToCell(f32 local_x, f32 local_y, f32 tile_units, i32& out_x, i32& out_y) {
    if (!std::isfinite(local_x) || !std::isfinite(local_y) || !std::isfinite(tile_units) || tile_units <= 0.0f) {
        out_x = out_y = 0;
        return;
    }
    const auto to_cell = [tile_units](f32 local) {
        const f64 cell = std::floor(static_cast<f64>(local) / tile_units);
        return static_cast<i32>(std::clamp(cell, static_cast<f64>(std::numeric_limits<i32>::min()),
                                           static_cast<f64>(std::numeric_limits<i32>::max())));
    };
    out_x = to_cell(local_x);
    out_y = to_cell(local_y);
}

} // namespace aether::sprite2d
