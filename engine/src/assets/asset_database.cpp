#include "aether/assets/asset_database.h"
#include "aether/assets/asset_ref.h"
#include "aether/assets/gltf_references.h"

#include "aether/core/json_util.h"
#include "aether/core/log.h"
#include "aether/platform/filesystem.h"
#include "aether/reflection/serialize.h"
#include "aether/scene/entity_guid.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <limits>
#include <map>
#include <system_error>
#include <unordered_set>

namespace aether::assets {

namespace stdfs = std::filesystem;
using reflect::Json;

// ---------------------------------------------------------------------------
// AssetGuid (same generation and text form as EntityGuid)
// ---------------------------------------------------------------------------

AssetGuid NewAssetGuid() {
    EntityGuid g = NewEntityGuid();
    return AssetGuid{g.hi, g.lo};
}

AssetGuid DeriveSubAssetGuid(const AssetGuid& parent, std::string_view importer, std::string_view key) {
    // Two FNV-1a 64 streams with different offset bases over a length-prefixed
    // encoding (so ("ab","c") != ("a","bc")), each finished with a SplitMix64
    // mix. Not cryptographic; only needs to be stable and well spread.
    auto mix = [](u64 x) {
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ull;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebull;
        return x ^ (x >> 31);
    };
    u64 a = 0xcbf29ce484222325ull;
    u64 b = 0x84222325cbf29ce4ull;
    auto byte = [&](unsigned char c) {
        a = (a ^ c) * 0x100000001b3ull;
        b = (b ^ static_cast<unsigned char>(c ^ 0x5a)) * 0x100000001b3ull;
    };
    auto word = [&](u64 v) {
        for (int i = 0; i < 8; ++i) byte(static_cast<unsigned char>(v >> (8 * i)));
    };
    auto text = [&](std::string_view s) {
        word(s.size());
        for (char c : s) byte(static_cast<unsigned char>(c));
    };
    text("aether.subasset.v1");
    word(parent.hi);
    word(parent.lo);
    text(importer);
    text(key);
    AssetGuid g{mix(a ^ mix(b)), mix(b + 0x9e3779b97f4a7c15ull) ^ a};
    g.hi = (g.hi & ~0x000000000000F000ull) | 0x0000000000008000ull; // version 8
    g.lo = (g.lo & 0x3FFFFFFFFFFFFFFFull) | 0x8000000000000000ull; // RFC variant
    return g;
}

std::string ToString(const AssetGuid& guid) { return aether::ToString(EntityGuid{guid.hi, guid.lo}); }

bool ParseAssetGuid(std::string_view text, AssetGuid& out) {
    EntityGuid g;
    if (!ParseEntityGuid(text, g)) {
        return false;
    }
    out = AssetGuid{g.hi, g.lo};
    return true;
}

namespace detail {
nlohmann::json AssetGuidToJson(const void* object) { return ToString(*static_cast<const AssetGuid*>(object)); }
bool AssetGuidFromJson(const nlohmann::json& data, void* object) {
    return data.is_string() && ParseAssetGuid(data.get_ref<const std::string&>(), *static_cast<AssetGuid*>(object));
}
nlohmann::json AssetRefToJson(const void* object) {
    const AssetGuid& guid = *static_cast<const AssetGuid*>(object);
    return guid.IsNull() ? std::string() : ToString(guid);
}
bool AssetRefFromJson(const nlohmann::json& data, void* object) {
    if (!data.is_string()) {
        return false;
    }
    AssetGuid& guid = *static_cast<AssetGuid*>(object);
    const std::string& text = data.get_ref<const std::string&>();
    if (text.empty()) {
        guid = {};
        return true;
    }
    return ParseAssetGuid(text, guid);
}
} // namespace detail

// ---------------------------------------------------------------------------
// .ameta files
// ---------------------------------------------------------------------------

namespace {

constexpr usize kMaxAssetMetaBytes = 16 * 1024 * 1024;
constexpr usize kMaxDependencyScanBytes = 64 * 1024 * 1024;

void SetError(std::string* error, std::string message) {
    if (error != nullptr) {
        *error = std::move(message);
    }
}

std::string ToLower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return std::tolower(c); });
    return text;
}

stdfs::path MetaPathFor(const stdfs::path& source) {
    stdfs::path meta = source;
    meta += AssetMeta::kExtension;
    return meta;
}

bool IsHidden(const stdfs::path& relative) {
    for (const stdfs::path& part : relative) {
        std::string name = part.string();
        if (!name.empty() && name.front() == '.') {
            return true;
        }
    }
    return false;
}

std::string RelativeString(const stdfs::path& root, const stdfs::path& absolute) {
    return stdfs::relative(absolute, root).generic_string();
}

} // namespace

bool SaveAssetMeta(const stdfs::path& meta_file, const AssetMeta& meta, std::string* error) {
    Json json = Json::object();
    json["$type"] = "AssetMeta";
    json["$v"] = 1;
    json["guid"] = ToString(meta.guid);
    json["importer"] = meta.importer;
    json["importer_version"] = meta.importer_version;
    json["source_hash"] = meta.source_hash;
    json["settings"] = meta.settings.is_object() ? meta.settings : Json::object();
    json["labels"] = meta.labels;
    if (!meta.sub_assets.empty()) {
        Json subs = Json::object();
        for (const SubAssetMeta& sub : meta.sub_assets) {
            subs[sub.key] = {{"guid", ToString(sub.guid)}, {"importer", sub.importer}};
        }
        json["sub_assets"] = std::move(subs);
    }
    std::string text = json.dump(2);
    text.push_back('\n');
    // A cook saves the metadata of every imported asset, whether or not anything
    // about it changed. Writing identical bytes anyway changes the file's
    // modified time and, on a checkout with CRLF endings, leaves a freshly cooked
    // project looking modified in version control for no reason. Skip a save
    // whose content already matches; line endings are not a change.
    std::string existing;
    if (fs::ReadFileText(meta_file.string(), existing)) {
        const auto without_cr = [](std::string value) {
            value.erase(std::remove(value.begin(), value.end(), '\r'), value.end());
            return value;
        };
        if (without_cr(existing) == without_cr(text)) return true;
    }
    if (!fs::WriteFileAtomic(meta_file.string(), text.data(), text.size())) {
        SetError(error, "Couldn't write " + meta_file.string());
        return false;
    }
    return true;
}

bool LoadAssetMeta(const stdfs::path& meta_file, AssetMeta& out, std::string* error) {
    std::vector<u8> bytes;
    if (!fs::ReadFileBytes(meta_file.string(), bytes, kMaxAssetMetaBytes)) {
        SetError(error, "Couldn't read " + meta_file.string() + " or it is too large to be asset metadata");
        return false;
    }
    return LoadAssetMetaFromMemory(bytes, out, error);
}

bool LoadAssetMetaFromMemory(std::span<const u8> bytes, AssetMeta& out, std::string* error) {
    if (bytes.size() > kMaxAssetMetaBytes) {
        SetError(error, "Input is too large to be asset metadata");
        return false;
    }
    Json json = Json::parse(bytes.begin(), bytes.end(), nullptr, /*allow_exceptions=*/false);
    if (json.is_discarded() || !json.is_object()) {
        SetError(error, "Input isn't an asset metadata file");
        return false;
    }
    const auto type = json.find("$type");
    if (type == json.end() || !type->is_string() || type->get_ref<const std::string&>() != "AssetMeta") {
        SetError(error, "Input isn't an asset metadata file");
        return false;
    }
    AssetMeta meta;
    if (!json.contains("guid") || !json["guid"].is_string() ||
        !ParseAssetGuid(json["guid"].get_ref<const std::string&>(), meta.guid) || meta.guid.IsNull()) {
        SetError(error, "Input has no valid asset guid");
        return false;
    }
    if (auto it = json.find("importer"); it != json.end() && it->is_string()) meta.importer = it->get<std::string>();
    if (auto it = json.find("importer_version"); it != json.end() && it->is_number_integer()) {
        const i64 version = it->get<i64>();
        if (version > 0 && static_cast<u64>(version) <= std::numeric_limits<u32>::max()) meta.importer_version = static_cast<u32>(version);
    }
    if (auto it = json.find("source_hash"); it != json.end() && it->is_string()) meta.source_hash = it->get<std::string>();
    if (auto it = json.find("settings"); it != json.end() && it->is_object()) {
        meta.settings = *it;
    }
    if (auto it = json.find("labels"); it != json.end() && it->is_array()) {
        for (const Json& label : *it) {
            if (label.is_string()) {
                meta.labels.push_back(label.get<std::string>());
            }
        }
    }
    if (auto it = json.find("sub_assets"); it != json.end() && it->is_object()) {
        for (const auto& [key, entry] : it->items()) {
            SubAssetMeta sub;
            sub.key = key;
            if (!entry.is_object() || !entry.contains("guid") || !entry["guid"].is_string() ||
                !ParseAssetGuid(entry["guid"].get_ref<const std::string&>(), sub.guid) || sub.guid.IsNull()) {
                continue; // dropped; the next import gives the key a new GUID
            }
            if (auto importer = entry.find("importer"); importer != entry.end() && importer->is_string()) sub.importer = importer->get<std::string>();
            meta.sub_assets.push_back(std::move(sub));
        }
        std::sort(meta.sub_assets.begin(), meta.sub_assets.end(),
                  [](const SubAssetMeta& a, const SubAssetMeta& b) { return a.key < b.key; });
    }
    out = std::move(meta);
    return true;
}

std::string ImporterForExtension(const stdfs::path& file) {
    static const std::map<std::string, std::string> kImporters = {
        {".aesc", "Scene"},   {".png", "Texture"},  {".jpg", "Texture"}, {".jpeg", "Texture"}, {".tga", "Texture"}, {".bmp", "Texture"},
        {".hdr", "Texture"},  {".gltf", "Model"},  {".glb", "Model"},    {".ascene", "Scene"}, {".aprefab", "Prefab"}, {".aaction", "InputAction"}, {".amapping", "InputMapping"},
        {".abp", "Blueprint"}, {".aatlas", "SpriteAtlas"}, {".atileset", "Tileset"}, {".atilemap", "Tilemap"}, {".asequence", "Sequence"}, {".astrings", "StringTable"}, {".aeffect", "GameplayEffect"}, {".aability", "GameplayAbility"}, {".aitem", "ItemDefinition"}, {".aquest", "QuestDefinition"}, {".arecipe", "RecipeDefinition"}, {".aloot", "LootTableDefinition"}, {".adialogue", "DialogueDefinition"}, {".aachievement", "AchievementDefinition"}, {".acue", "SoundCue"}, {".wav", "Sound"},    {".ogg", "Sound"},   {".flac", "Sound"},   {".mp3", "Sound"},    {".luau", "Script"},
        {".hlsl", "Shader"},  {".ttf", "Font"},    {".otf", "Font"},
        {".aui", "UILayout"}, {".atheme", "UITheme"}, // UI layouts and themes, shown by WidgetComponent and read by path
        {".aanim", "AnimGraph"}, {".amontage", "AnimMontage"}, {".ablend", "BlendSpace"}, // animation data, read by path (M8.6)
        {".avfx", "ParticleSystem"}, // particle systems, read by path by the player's particle world (M8.7)
        {".amat", "Material"}, {".abt", "BehaviorTree"}, // graphs the editor's own tools write (Stage 3 openers)
        {".aterrain", "Terrain"}, {".afoliage", "Foliage"}, // the world tools' assets (Stage 6)
    };
    auto it = kImporters.find(ToLower(file.extension().string()));
    return it != kImporters.end() ? it->second : std::string();
}

std::string HashFile(const stdfs::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) {
        return {};
    }
    u64 hash = 0xcbf29ce484222325ull;
    std::array<u8, 64 * 1024> buffer{};
    while (input) {
        input.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const std::streamsize count = input.gcount();
        for (std::streamsize i = 0; i < count; ++i) {
            hash ^= buffer[static_cast<usize>(i)];
            hash *= 0x100000001b3ull;
        }
    }
    if (input.bad() || !input.eof()) {
        return {};
    }
    char text[32];
    std::snprintf(text, sizeof(text), "fnv1a64:%016llx", static_cast<unsigned long long>(hash));
    return text;
}

// ---------------------------------------------------------------------------
// AssetDatabase
// ---------------------------------------------------------------------------

AssetDatabase::AssetDatabase(stdfs::path content_root) : root_(std::move(content_root)) {}

ScanResult AssetDatabase::Scan() {
    ScanResult result;
    records_.clear();
    by_path_.clear();

    std::error_code ec;
    if (!stdfs::is_directory(root_, ec)) {
        result.warnings.push_back(root_.string() + " isn't a folder");
        return result;
    }

    // 1. Collect every source and every .ameta (sorted, for determinism).
    std::vector<stdfs::path> sources;
    std::vector<stdfs::path> metas;
    for (auto it = stdfs::recursive_directory_iterator(root_, ec); !ec && it != stdfs::recursive_directory_iterator();
         it.increment(ec)) {
        const stdfs::path relative = stdfs::relative(it->path(), root_);
        if (IsHidden(relative)) {
            if (it->is_directory()) {
                it.disable_recursion_pending();
            }
            continue;
        }
        if (!it->is_regular_file()) {
            continue;
        }
        if (ToLower(it->path().extension().string()) == AssetMeta::kExtension) {
            metas.push_back(it->path());
        } else if (!ImporterForExtension(it->path()).empty()) {
            sources.push_back(it->path());
        }
    }
    std::sort(sources.begin(), sources.end());
    std::sort(metas.begin(), metas.end());

    // 2. Load every .ameta; resolve duplicate GUIDs oldest-first.
    struct LoadedMeta {
        stdfs::path meta_file;
        stdfs::path source;
        AssetMeta meta;
        stdfs::file_time_type written;
    };
    std::vector<LoadedMeta> loaded;
    std::unordered_map<std::string, bool> unreadable; // sources whose .ameta couldn't be read
    for (const stdfs::path& meta_file : metas) {
        LoadedMeta entry;
        std::string error;
        if (!LoadAssetMeta(meta_file, entry.meta, &error)) {
            // Never overwrite it: a common cause is a version-control merge
            // conflict, and replacing the file would lose the asset's GUID
            // (breaking every reference to it). Skip the asset until fixed.
            stdfs::path source = meta_file;
            source.replace_extension();
            unreadable[RelativeString(root_, source)] = true;
            result.warnings.push_back(error + "; the asset is skipped until its .ameta is fixed");
            continue;
        }
        entry.meta_file = meta_file;
        entry.source = meta_file;
        entry.source.replace_extension(); // strip ".ameta"
        entry.written = stdfs::last_write_time(meta_file, ec);
        loaded.push_back(std::move(entry));
    }
    std::stable_sort(loaded.begin(), loaded.end(),
                     [](const LoadedMeta& a, const LoadedMeta& b) { return a.written < b.written; });

    std::unordered_map<std::string, bool> has_meta;
    for (LoadedMeta& entry : loaded) {
        bool changed = false;
        if (records_.count(entry.meta.guid) != 0) {
            AssetGuid old = entry.meta.guid;
            entry.meta.guid = NewAssetGuid();
            changed = true;
            result.warnings.push_back(RelativeString(root_, entry.source) + " had the same GUID (" + ToString(old) +
                                      ") as another asset, e.g. copied with its .ameta; gave it a new one");
            ++result.duplicates_fixed;
        }
        // Sub-asset GUIDs are copied along with the .ameta too.
        for (SubAssetMeta& sub : entry.meta.sub_assets) {
            if (records_.count(sub.guid) != 0 || sub.guid == entry.meta.guid) {
                sub.guid = NewAssetGuid();
                changed = true;
                ++result.duplicates_fixed;
            }
        }
        if (changed) {
            std::string meta_error;
            if (!SaveAssetMeta(entry.meta_file, entry.meta, &meta_error))
                AETHER_LOG_WARN("Assets", "Couldn't write %s: %s", entry.meta_file.string().c_str(), meta_error.c_str());
        }
        AssetRecord record;
        record.guid = entry.meta.guid;
        record.path = RelativeString(root_, entry.source);
        record.importer = entry.meta.importer.empty() ? ImporterForExtension(entry.source) : entry.meta.importer;
        record.missing = !stdfs::exists(entry.source, ec);
        if (record.missing) {
            ++result.missing;
        } else {
            record.source_hash = HashFile(entry.source);
            record.needs_import = record.source_hash != entry.meta.source_hash;
        }
        for (const SubAssetMeta& sub : entry.meta.sub_assets) {
            AssetRecord sub_record;
            sub_record.guid = sub.guid;
            sub_record.path = record.path + "#" + sub.key;
            sub_record.importer = sub.importer;
            sub_record.source_hash = record.source_hash;
            sub_record.missing = record.missing;
            sub_record.parent = record.guid;
            sub_record.sub_key = sub.key;
            record.sub_assets.push_back(sub.guid);
            by_path_[sub_record.path] = sub.guid;
            records_[sub.guid] = std::move(sub_record);
        }
        has_meta[record.path] = true;
        by_path_[record.path] = record.guid;
        records_[record.guid] = std::move(record);
    }

    // 3. Sources without an .ameta get one.
    for (const stdfs::path& source : sources) {
        const std::string relative = RelativeString(root_, source);
        if (has_meta.count(relative) != 0 || unreadable.count(relative) != 0) {
            continue;
        }
        AssetMeta meta;
        meta.guid = NewAssetGuid();
        meta.importer = ImporterForExtension(source);
        std::string error;
        if (!SaveAssetMeta(MetaPathFor(source), meta, &error)) {
            result.warnings.push_back(error);
            continue;
        }
        AssetRecord record;
        record.guid = meta.guid;
        record.path = relative;
        record.importer = meta.importer;
        record.source_hash = HashFile(source);
        record.needs_import = true;
        by_path_[relative] = record.guid;
        records_[record.guid] = std::move(record);
        ++result.created_meta;
    }

    RebuildDependencies();

    result.assets = records_.size();
    for (const auto& [guid, record] : records_) {
        result.needs_import += record.needs_import ? 1 : 0;
    }
    for (const std::string& warning : result.warnings) {
        AETHER_LOG_WARN("Assets", "%s", warning.c_str());
    }
    return result;
}

namespace {

// Every substring shaped like a UUID (8-4-4-4-12 hex digits) in `bytes`. JSON
// and MessagePack both store strings as raw UTF-8, so this finds saved
// AssetRef GUIDs in either scene format without parsing it.
constexpr usize kGuidTextBytes = 36;

// Returns the first offset not examined, so a streaming caller can carry the
// short tail to the next block without dropping or rescanning a GUID.
usize AppendGuidStrings(const u8* bytes, usize size, std::vector<AssetGuid>& found) {
    usize i = 0;
    for (; i + kGuidTextBytes <= size; ++i) {
        // Check the rare fixed positions before examining any hex digits.
        const u8* candidate = bytes + i;
        if (candidate[8] != '-' || candidate[13] != '-' ||
            candidate[18] != '-' || candidate[23] != '-') continue;
        AssetGuid guid;
        if (ParseAssetGuid(std::string_view(reinterpret_cast<const char*>(candidate), kGuidTextBytes), guid)) {
            found.push_back(guid);
            i += kGuidTextBytes - 1;
        }
    }
    return i;
}

// Reference discovery only examines strings and object fields. Tilemaps can
// have millions of numeric array entries; parse and validate them, but do not
// materialize those entries in the dependency scan's JSON tree.
class TilemapDependencySax final : public Json::json_sax_t {
public:
    Json root;

    bool null() override { return SkipScalar(); }
    bool boolean(bool) override { return SkipScalar(); }
    bool number_integer(Json::number_integer_t) override { return SkipScalar(); }
    bool number_unsigned(Json::number_unsigned_t) override { return SkipScalar(); }
    bool number_float(Json::number_float_t, const std::string&) override { return SkipScalar(); }
    bool binary(Json::binary_t&) override { return SkipScalar(); }
    bool string(std::string& value) override {
        Append(std::move(value));
        return true;
    }
    bool start_object(std::size_t) override { return Push(Json::object()); }
    bool start_array(std::size_t) override { return Push(Json::array()); }
    bool end_object() override { return Pop(); }
    bool end_array() override { return Pop(); }
    bool key(std::string& name) override {
        next_field_ = &(*parents_.back())[name];
        return true;
    }
    bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception&) override {
        return false;
    }

private:
    bool SkipScalar() {
        // Keep a placeholder in objects: the last duplicate key must still
        // replace an earlier string, even when its new value is not a string.
        if (!parents_.empty() && parents_.back()->is_object()) Append(nullptr);
        return true;
    }
    Json* Append(Json value) {
        if (parents_.empty()) {
            root = std::move(value);
            return &root;
        }
        Json& parent = *parents_.back();
        if (parent.is_array()) {
            parent.push_back(std::move(value));
            return &parent.back();
        }
        *next_field_ = std::move(value);
        return next_field_;
    }
    bool Push(Json value) {
        parents_.push_back(Append(std::move(value)));
        return true;
    }
    bool Pop() {
        parents_.pop_back();
        return true;
    }

    std::vector<Json*> parents_;
    Json* next_field_ = nullptr;
};

Json ParseTilemapDependencies(const std::vector<u8>& bytes) {
    TilemapDependencySax sax;
    if (!Json::sax_parse(bytes.begin(), bytes.end(), &sax)) return Json(Json::value_t::discarded);
    return std::move(sax.root);
}

// A valid v1 tilemap can exceed the general document scan limit. Keep the
// same two scans, but use bounded input buffers and the tilemap-specific SAX
// projection instead of holding the whole source or all of its cells.
bool ScanLargeTilemap(const std::string& path, std::vector<AssetGuid>& guids, Json& document) {
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    if (!file || file.tellg() <= static_cast<std::streamoff>(kMaxDependencyScanBytes)) return false;
    if (!file.seekg(0)) return false;
    std::array<u8, 64 * 1024> buffer;
    usize tail = 0;
    while (file.read(reinterpret_cast<char*>(buffer.data() + tail),
                     static_cast<std::streamsize>(buffer.size() - tail)) || file.gcount() > 0) {
        const usize size = tail + static_cast<usize>(file.gcount());
        const usize consumed = AppendGuidStrings(buffer.data(), size, guids);
        tail = size - consumed;
        std::memmove(buffer.data(), buffer.data() + consumed, tail);
    }
    if (file.bad() || !file.eof()) return false;
    file.clear();
    if (!file.seekg(0)) return false;
    TilemapDependencySax sax;
    if (Json::sax_parse(file, &sax)) document = std::move(sax.root);
    return !file.bad();
}

} // namespace

void AssetDatabase::RebuildDependencies() {
    referencers_.clear();
    for (auto& [guid, record] : records_) {
        record.dependencies.clear();
        if (record.missing || record.IsSubAsset()) {
            continue;
        }
        if (record.importer == "Model") {
            // A .gltf names its textures by relative path, not GUID.
            for (const GltfFileReference& ref : GltfFileReferences(root_, record.path)) {
                auto it = by_path_.find(ref.path);
                if (!ref.path.empty() && it != by_path_.end() && it->second != guid) {
                    record.dependencies.push_back(it->second);
                }
            }
        } else if (record.importer == "ParticleSystem") {
            // A .avfx names its renderers' materials (textures) and meshes by path, not GUID (M8.7): they ship with it.
            std::vector<u8> source;
            if (!fs::ReadFileBytes(Absolute(record.path).string(), source, kMaxDependencyScanBytes)) {
                AETHER_LOG_WARN("Assets", "Skipping dependency scan for unreadable or oversized asset: %s", record.path.c_str());
                continue;
            }
            const nlohmann::json document = nlohmann::json::parse(source.begin(), source.end(), nullptr, false);
            std::vector<const nlohmann::json*> stack{&document};
            while (!stack.empty()) {
                const nlohmann::json& node = *stack.back();
                stack.pop_back();
                if (node.is_array()) {
                    for (const nlohmann::json& child : node) stack.push_back(&child);
                } else if (node.is_object()) {
                    for (auto it = node.begin(); it != node.end(); ++it) {
                        if ((it.key() == "material" || it.key() == "mesh") && it.value().is_string()) {
                            const auto found = by_path_.find(it.value().get<std::string>());
                            if (found != by_path_.end() && found->second != guid) record.dependencies.push_back(found->second);
                        } else {
                            stack.push_back(&it.value());
                        }
                    }
                }
            }
            std::sort(record.dependencies.begin(), record.dependencies.end());
            record.dependencies.erase(std::unique(record.dependencies.begin(), record.dependencies.end()), record.dependencies.end());
            for (const AssetGuid& dependency : record.dependencies) referencers_[dependency].push_back(guid);
            continue;
        } else if (record.importer != "Scene" && record.importer != "Prefab" && record.importer != "SpriteAtlas" &&
                   record.importer != "Tileset" && record.importer != "Tilemap" && record.importer != "Sequence" &&
                   record.importer != "SoundCue" && record.importer != "UILayout" && record.importer != "UITheme" &&
                   record.importer != "AnimGraph" && record.importer != "AnimMontage" && record.importer != "BlendSpace" &&
                   record.importer != "ParticleSystem" &&
                   record.importer != "Material") { // its textures are GUID parameters: a graph cooked without them draws nothing
            continue;
        }
        std::vector<u8> bytes;
        std::vector<AssetGuid> guids;
        Json document(Json::value_t::discarded);
        if (record.importer != "Model") {
            const std::string source_path = Absolute(record.path).string();
            if (fs::ReadFileBytes(source_path, bytes, kMaxDependencyScanBytes)) {
                AppendGuidStrings(bytes.data(), bytes.size(), guids);
                document = record.importer == "Tilemap" ? ParseTilemapDependencies(bytes)
                                                        : Json::parse(bytes.begin(), bytes.end(), nullptr, false);
            } else if (record.importer != "Tilemap" || !ScanLargeTilemap(source_path, guids, document)) {
                AETHER_LOG_WARN("Assets", "Skipping dependency scan for unreadable or oversized asset: %s", source_path.c_str());
                continue;
            }
        }
        for (const AssetGuid& referenced : guids) {
            // Entity GUIDs share the format; only known asset GUIDs count.
            if (referenced != guid && records_.count(referenced) != 0) {
                record.dependencies.push_back(referenced);
            }
        }
        // Paths written as plain strings are how several components name their
        // asset: a sound cue on an AudioSource, a widget's UI layout, a
        // sequence's audio key. Binary scenes retain only their raw GUIDs.
        if (!document.is_discarded()) {
            // These explicit 2D fields name assets even when their GUIDs are no
            // longer indexed. Keep the missing edge so validation and strict
            // cooking can flag it, without treating arbitrary UUIDs as assets.
            const char* target = record.importer == "Tilemap" ? "tileset"
                                 : (record.importer == "SpriteAtlas" || record.importer == "Tileset") ? "texture"
                                 : nullptr;
            if (target && JsonString(document, "$type") == record.importer) {
                AssetGuid referenced;
                if (ParseAssetGuid(JsonString(document, target), referenced) &&
                    !referenced.IsNull() && referenced != guid) {
                    record.dependencies.push_back(referenced);
                }
            }
            std::vector<const nlohmann::json*> stack{&document};
            while (!stack.empty()) {
                const nlohmann::json& node = *stack.back();
                stack.pop_back();
                if (node.is_array()) {
                    for (const nlohmann::json& child : node) stack.push_back(&child);
                } else if (node.is_object()) {
                    for (auto it = node.begin(); it != node.end(); ++it) stack.push_back(&it.value());
                } else if (node.is_string()) {
                    const auto found = by_path_.find(node.get<std::string>());
                    if (found != by_path_.end() && found->second != guid) record.dependencies.push_back(found->second);
                }
            }
        }
        std::sort(record.dependencies.begin(), record.dependencies.end());
        record.dependencies.erase(std::unique(record.dependencies.begin(), record.dependencies.end()),
                                  record.dependencies.end());
        for (const AssetGuid& dependency : record.dependencies) {
            referencers_[dependency].push_back(guid);
        }
    }
}

std::vector<const AssetRecord*> AssetDatabase::Referencers(const AssetGuid& guid) const {
    std::vector<const AssetRecord*> result;
    if (auto it = referencers_.find(guid); it != referencers_.end()) {
        for (const AssetGuid& referencer : it->second) {
            if (const AssetRecord* record = Find(referencer)) {
                result.push_back(record);
            }
        }
    }
    std::sort(result.begin(), result.end(), [](const AssetRecord* a, const AssetRecord* b) { return a->path < b->path; });
    return result;
}

bool AssetDatabase::Delete(const AssetGuid& guid_ref, bool force, std::string* error) {
    // A copy: callers commonly pass a reference into the very record this
    // erases (db.Delete(db.FindByPath(p)->guid, ...)).
    const AssetGuid guid = guid_ref;
    auto it = records_.find(guid);
    if (it == records_.end()) {
        SetError(error, "No asset with GUID " + ToString(guid));
        return false;
    }
    if (it->second.IsSubAsset()) {
        SetError(error, it->second.path + " is part of another asset; delete its source instead");
        return false;
    }
    // Users of the asset or any of its sub-assets, from outside it.
    std::vector<const AssetRecord*> users = Referencers(guid);
    std::unordered_set<AssetGuid> user_guids;
    user_guids.reserve(users.size());
    for (const AssetRecord* user : users) {
        user_guids.insert(user->guid);
    }
    for (const AssetGuid& sub : it->second.sub_assets) {
        for (const AssetRecord* user : Referencers(sub)) {
            if (user_guids.insert(user->guid).second) {
                users.push_back(user);
            }
        }
    }
    std::sort(users.begin(), users.end(), [](const AssetRecord* a, const AssetRecord* b) { return a->path < b->path; });
    if (!users.empty() && !force) {
        std::string message = it->second.path + " is used by " + std::to_string(users.size()) + " asset(s):";
        for (const AssetRecord* user : users) {
            message += " " + user->path;
        }
        SetError(error, message);
        return false;
    }
    const stdfs::path source = Absolute(it->second.path);
    std::error_code ec;
    stdfs::remove(source, ec);
    stdfs::remove(MetaPathFor(source), ec);
    const std::vector<AssetGuid> subs = it->second.sub_assets;
    for (const AssetGuid& sub : subs) {
        EraseRecord(sub);
    }
    EraseRecord(guid);
    return true;
}

void AssetDatabase::EraseRecord(const AssetGuid& guid_ref) {
    const AssetGuid guid = guid_ref;
    auto it = records_.find(guid);
    if (it == records_.end()) {
        return;
    }
    by_path_.erase(it->second.path);
    // Remove this record from the reverse edges of its dependencies.
    for (const AssetGuid& dependency : it->second.dependencies) {
        if (auto refs = referencers_.find(dependency); refs != referencers_.end()) {
            auto& list = refs->second;
            list.erase(std::remove(list.begin(), list.end(), guid), list.end());
        }
    }
    // Remove the deleted GUID from only the records that refer to it.
    if (auto refs = referencers_.find(guid); refs != referencers_.end()) {
        for (const AssetGuid& referencer : refs->second) {
            if (auto record = records_.find(referencer); record != records_.end()) {
                auto& dependencies = record->second.dependencies;
                dependencies.erase(std::remove(dependencies.begin(), dependencies.end(), guid), dependencies.end());
            }
        }
        referencers_.erase(refs);
    }
    records_.erase(it);
}

const AssetRecord* AssetDatabase::Find(const AssetGuid& guid) const {
    auto it = records_.find(guid);
    return it != records_.end() ? &it->second : nullptr;
}

const AssetRecord* AssetDatabase::FindByPath(const std::string& path) const {
    auto it = by_path_.find(path);
    return it != by_path_.end() ? Find(it->second) : nullptr;
}

std::vector<const AssetRecord*> AssetDatabase::AllUnsorted() const {
    std::vector<const AssetRecord*> all;
    all.reserve(records_.size());
    for (const auto& [guid, record] : records_) {
        all.push_back(&record);
    }
    return all;
}

std::vector<const AssetRecord*> AssetDatabase::All() const {
    std::vector<const AssetRecord*> all = AllUnsorted();
    std::sort(all.begin(), all.end(), [](const AssetRecord* a, const AssetRecord* b) { return a->path < b->path; });
    return all;
}

std::vector<const AssetRecord*> AssetDatabase::FindByImporter(const std::string& importer) const {
    std::vector<const AssetRecord*> result;
    for (const auto& [guid, record] : records_) {
        (void)guid;
        if (record.importer == importer) {
            result.push_back(&record);
        }
    }
    return result;
}

bool AssetDatabase::Move(const AssetGuid& guid_ref, const std::string& new_path, std::string* error) {
    const AssetGuid guid = guid_ref; // may refer into the record being updated
    auto it = records_.find(guid);
    if (it == records_.end()) {
        SetError(error, "No asset with GUID " + ToString(guid));
        return false;
    }
    AssetRecord& record = it->second;
    if (record.IsSubAsset()) {
        SetError(error, record.path + " is part of another asset; move its source instead");
        return false;
    }
    if (new_path.find('#') != std::string::npos) {
        SetError(error, "Asset paths can't contain '#'");
        return false;
    }
    const stdfs::path from = Absolute(record.path);
    const stdfs::path to = Absolute(new_path);
    std::error_code ec;
    if (stdfs::exists(to, ec) || stdfs::exists(MetaPathFor(to), ec)) {
        SetError(error, new_path + " already exists");
        return false;
    }
    stdfs::create_directories(to.parent_path(), ec);
    if (!record.missing) {
        stdfs::rename(from, to, ec);
        if (ec) {
            SetError(error, "Couldn't move " + record.path + ": " + ec.message());
            return false;
        }
    }
    stdfs::rename(MetaPathFor(from), MetaPathFor(to), ec);
    if (ec) {
        SetError(error, "Couldn't move the .ameta of " + record.path + ": " + ec.message());
        if (!record.missing) {
            std::error_code undo_ec;
            stdfs::rename(to, from, undo_ec); // put the source back so they stay paired
        }
        return false;
    }
    by_path_.erase(record.path);
    record.path = stdfs::path(new_path).generic_string();
    by_path_[record.path] = guid;
    for (const AssetGuid& sub_guid : record.sub_assets) {
        AssetRecord& sub = records_[sub_guid];
        by_path_.erase(sub.path);
        sub.path = record.path + "#" + sub.sub_key;
        by_path_[sub.path] = sub_guid;
    }
    return true;
}

stdfs::path AssetDatabase::SourcePath(const AssetGuid& guid) const {
    const AssetRecord* record = Find(guid);
    if (record != nullptr && record->IsSubAsset()) {
        record = Find(record->parent);
    }
    return record != nullptr ? Absolute(record->path) : stdfs::path();
}

stdfs::path AssetDatabase::MetaPath(const AssetGuid& guid) const {
    const stdfs::path source = SourcePath(guid);
    return source.empty() ? source : MetaPathFor(source);
}

std::vector<AssetGuid> AssetDatabase::SetSubAssets(const AssetGuid& source_ref,
                                                   const std::vector<SubAssetMeta>& sub_assets, std::string* error) {
    const AssetGuid source = source_ref;
    auto it = records_.find(source);
    if (it == records_.end() || it->second.IsSubAsset()) {
        SetError(error, "No source asset with GUID " + ToString(source));
        return {};
    }
    std::unordered_set<std::string> seen_keys;
    seen_keys.reserve(sub_assets.size());
    for (const SubAssetMeta& sub : sub_assets) {
        const std::string& key = sub.key;
        if (key.empty()) {
            SetError(error, "Sub-asset keys can't be empty");
            return {};
        }
        if (!seen_keys.insert(key).second) {
            SetError(error, "Duplicate sub-asset key \"" + key + "\"");
            return {};
        }
    }
    const stdfs::path meta_file = MetaPath(source);
    AssetMeta meta;
    if (!LoadAssetMeta(meta_file, meta, error)) {
        return {};
    }

    std::unordered_map<std::string, AssetGuid> existing;
    for (const SubAssetMeta& sub : meta.sub_assets) {
        existing[sub.key] = sub.guid;
    }
    std::vector<AssetGuid> guids;
    std::vector<SubAssetMeta> updated;
    std::unordered_set<AssetGuid> current_guids;
    current_guids.reserve(sub_assets.size());
    for (const SubAssetMeta& wanted : sub_assets) {
        SubAssetMeta sub = wanted;
        auto found = existing.find(sub.key);
        // Persisted GUIDs are kept (scenes and prefabs reference them); new ones are
        // derived, not random, so a fresh cook of uncommitted sub-assets is reproducible.
        sub.guid = found != existing.end() ? found->second : DeriveSubAssetGuid(source, sub.importer, sub.key);
        if (found == existing.end()) {
            auto clash = records_.find(sub.guid);
            if (clash != records_.end() && clash->second.parent != source) {
                sub.guid = NewAssetGuid(); // astronomically unlikely clash with another asset
            }
        }
        guids.push_back(sub.guid);
        current_guids.insert(sub.guid);
        updated.push_back(std::move(sub));
    }
    std::sort(updated.begin(), updated.end(), [](const SubAssetMeta& a, const SubAssetMeta& b) { return a.key < b.key; });
    meta.sub_assets = updated;
    if (!SaveAssetMeta(meta_file, meta, error)) {
        return {};
    }

    // Update the records: drop keys no longer produced, add or refresh the rest.
    const std::vector<AssetGuid> old_subs = it->second.sub_assets;
    for (const AssetGuid& old : old_subs) {
        if (current_guids.count(old) == 0) {
            EraseRecord(old);
        }
    }
    AssetRecord& record = records_[source];
    record.sub_assets.clear();
    for (const SubAssetMeta& sub : updated) {
        AssetRecord sub_record;
        sub_record.guid = sub.guid;
        sub_record.path = record.path + "#" + sub.key;
        sub_record.importer = sub.importer;
        sub_record.source_hash = record.source_hash;
        sub_record.missing = record.missing;
        sub_record.parent = source;
        sub_record.sub_key = sub.key;
        record.sub_assets.push_back(sub.guid);
        by_path_[sub_record.path] = sub.guid;
        records_[sub.guid] = std::move(sub_record);
    }
    return guids;
}

bool AssetDatabase::MarkImported(const AssetGuid& guid, std::string* error, u32 importer_version) {
    auto it = records_.find(guid);
    if (it == records_.end() || it->second.missing) {
        SetError(error, "No asset source for GUID " + ToString(guid));
        return false;
    }
    AssetRecord& record = it->second;
    if (record.IsSubAsset()) {
        SetError(error, record.path + " is imported with its source");
        return false;
    }
    const stdfs::path meta_file = MetaPathFor(Absolute(record.path));
    AssetMeta meta;
    if (!LoadAssetMeta(meta_file, meta, error)) {
        return false;
    }
    record.source_hash = HashFile(Absolute(record.path));
    meta.source_hash = record.source_hash;
    if (importer_version != 0) {
        meta.importer_version = importer_version;
    }
    if (!SaveAssetMeta(meta_file, meta, error)) {
        return false;
    }
    record.needs_import = false;
    for (const AssetGuid& sub : record.sub_assets) {
        records_[sub].source_hash = record.source_hash;
    }
    return true;
}

std::vector<AssetIssue> ValidateAssets(const AssetDatabase& database) {
    std::vector<AssetIssue> issues;
    // All() is sorted by path and each record's dependencies are sorted, so the result is
    // deterministic without a final sort.
    for (const AssetRecord* record : database.All()) {
        if (record == nullptr) continue;
        if (record->missing) {
            AssetIssue issue;
            issue.kind = AssetIssueKind::MissingSource;
            issue.guid = record->guid;
            issue.path = record->path;
            issues.push_back(std::move(issue));
        }
        for (const AssetGuid& dependency : record->dependencies) {
            const AssetRecord* referenced = database.Find(dependency);
            if (referenced && !referenced->missing) continue;
            AssetIssue issue;
            issue.kind = AssetIssueKind::BrokenDependency;
            issue.guid = record->guid;
            issue.path = record->path;
            issue.dependency = dependency;
            issues.push_back(std::move(issue));
        }
    }
    return issues;
}

} // namespace aether::assets
