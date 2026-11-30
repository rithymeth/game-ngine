#include "aether/assets/gltf_loader.h"
#include "aether/assets/glb_view.h"

#include "aether/core/log.h"
#include "aether/math/quaternion.h"
#include "aether/platform/filesystem.h"

#include <nlohmann/json.hpp>
#include <meshoptimizer.h>

#include <algorithm>
#include <filesystem>
#include <cstdarg>
#include <cstdio>
#include <array>
#include <cmath>
#include <cstring>
#include <limits>
#include <optional>
#include <span>

namespace aether::assets {

namespace {

namespace stdfs = std::filesystem;
using Json = nlohmann::json;

// The first error of the current LoadGltf on this thread, for callers that report it (the cooker).
thread_local std::string t_first_error;

void GltfError(const char* fmt, ...) {
    char text[1024];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    if (t_first_error.empty()) t_first_error = text;
    AETHER_LOG_ERROR("glTF", "%s", text);
}
// Why the last ResolveAccessor on this thread said no, for the warning of the primitive that was skipped or the attribute that was ignored because of it.
thread_local std::string t_accessor_problem;
bool AccessorProblem(const char* fmt, ...) {
    char text[512];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    t_accessor_problem = text;
    return false;
}
// A warning on the scene being loaded, and in the log.
void SceneWarning(GltfScene& scene, const char* fmt, ...) {
    char text[768];
    va_list args;
    va_start(args, fmt);
    std::vsnprintf(text, sizeof(text), fmt, args);
    va_end(args);
    scene.warnings.push_back(text);
    AETHER_LOG_WARN("glTF", "%s", text);
}
constexpr usize kMaxJsonBytes = 32 * 1024 * 1024;
constexpr usize kMaxBufferBytes = 512 * 1024 * 1024;

std::vector<u8> DecodeBase64(const std::string& text) {
    static const std::string kAlphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::array<int, 256> reverse{};
    reverse.fill(-1);
    for (usize i = 0; i < kAlphabet.size(); ++i) {
        reverse[static_cast<u8>(kAlphabet[i])] = static_cast<int>(i);
    }

    std::vector<u8> out;
    u32 value = 0;
    int bits = -8;
    for (u8 c : text) {
        if (c == '=') {
            break;
        }
        if (reverse[c] == -1) {
            continue; // skip whitespace/newlines
        }
        value = (value << 6) + static_cast<u32>(reverse[c]);
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<u8>((value >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return out;
}

std::string JoinPath(const std::string& dir, const std::string& relative) {
    if (dir.empty()) {
        return relative;
    }
    char last = dir.back();
    if (last == '/' || last == '\\') {
        return dir + relative;
    }
    return dir + "/" + relative;
}

// glTF URIs are percent-encoded (e.g. spaces as %20).
std::string UriDecode(const std::string& uri) {
    auto hex_val = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(uri.size());
    for (usize i = 0; i < uri.size(); ++i) {
        if (uri[i] == '%' && i + 2 < uri.size()) {
            int hi = hex_val(uri[i + 1]);
            int lo = hex_val(uri[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
                continue;
            }
        }
        out.push_back(uri[i]);
    }
    return out;
}

// A .glb container (glTF 2.0 binary): a 12-byte header (magic "glTF", version 2, total length), then chunks of {length, type, data}, the
// first JSON, the optional second BIN. Splits `bytes` into the two; false (with the reason) for anything malformed.
constexpr u32 kGlbMagic = 0x46546C67;     // "glTF"
constexpr u32 kGlbChunkJson = 0x4E4F534A; // "JSON"
constexpr u32 kGlbChunkBin = 0x004E4942;  // "BIN\0"

u32 ReadU32(std::span<const u8> bytes, usize offset) {
    u32 v = 0;
    std::memcpy(&v, bytes.data() + offset, sizeof(v));
    return v;
}

bool IsGlb(std::span<const u8> bytes) { return bytes.size() >= 4 && ReadU32(bytes, 0) == kGlbMagic; }

bool SplitGlb(std::span<const u8> bytes, std::string& json, std::span<const u8>& bin, bool& has_bin) {
    bin = {};
    has_bin = false;
    if (!IsGlb(bytes)) {
        GltfError("Not a GLB file (no \"glTF\" magic)");
        return false;
    }
    if (bytes.size() < 20) {
        GltfError("GLB file is too short for a header and a chunk (%zu bytes)", bytes.size());
        return false;
    }
    const u32 version = ReadU32(bytes, 4), length = ReadU32(bytes, 8);
    if (version != 2) {
        GltfError("GLB version %u is not supported (only 2)", version);
        return false;
    }
    if (length > bytes.size() || length < 20) {
        GltfError("GLB header length %u does not match the file (%zu bytes)", length, bytes.size());
        return false;
    }
    usize offset = 12;
    bool have_json = false;
    while (offset + 8 <= length) {
        const u32 chunk_length = ReadU32(bytes, offset), chunk_type = ReadU32(bytes, offset + 4);
        offset += 8;
        if (chunk_length > length - offset) {
            GltfError("GLB chunk of %u bytes runs past the end of the file", chunk_length);
            return false;
        }
        if (!have_json) {
            if (chunk_type != kGlbChunkJson) {
                GltfError("GLB's first chunk is not JSON");
                return false;
            }
            if (chunk_length > kMaxJsonBytes) {
                GltfError("GLB JSON chunk is larger than the %zu-byte limit", kMaxJsonBytes);
                return false;
            }
            json.assign(reinterpret_cast<const char*>(bytes.data() + offset), chunk_length);
            have_json = true;
        } else if (chunk_type == kGlbChunkBin && !has_bin) {
            if (chunk_length > kMaxBufferBytes) {
                GltfError("GLB BIN chunk is larger than the %zu-byte buffer budget", kMaxBufferBytes);
                return false;
            }
            bin = bytes.subspan(offset, chunk_length);
            has_bin = true;
        } // other chunk types are reserved: skipped, as the spec says
        offset += (chunk_length + 3u) & ~usize{3}; // chunks are 4-byte aligned
    }
    if (!have_json) {
        GltfError("GLB has no JSON chunk");
        return false;
    }
    return true;
}

// The public chunk-copy API and the disk loader retain their owned BIN.
bool CopyGlbChunks(std::span<const u8> bytes, std::string& json, std::vector<u8>& bin, bool& has_bin) {
    std::span<const u8> view;
    const bool ok = SplitGlb(bytes, json, view, has_bin);
    if (has_bin) bin.assign(view.begin(), view.end());
    return ok;
}

// Accessors consume read-only bytes. Data URIs, external files and meshopt
// output are owned; the GLB BIN can be borrowed for the synchronous parse.
struct GltfBuffer {
    std::vector<u8> owned;
    std::optional<std::span<const u8>> borrowed;

    std::span<const u8> View() const { return borrowed ? *borrowed : std::span<const u8>(owned); }
    usize size() const { return View().size(); }
    const u8* data() const { return View().data(); }
};

// The buffer data for one entry of "buffers". With no uri it is the GLB's BIN chunk (only buffer 0 may be that, per the spec), when the
// file is a GLB that has one.
bool ResolveBufferData(const Json& buffer_json, const std::string& base_dir, bool allow_external,
                       usize remaining_budget, GltfBuffer& out, const std::span<const u8>* glb_bin) {
    if (!buffer_json.contains("uri")) {
        if (glb_bin == nullptr) {
            GltfError("Buffer with no uri, but the file is not a GLB with a BIN chunk");
            return false;
        }
        if (glb_bin->size() > remaining_budget) {
            GltfError("GLB BIN chunk exceeds the glTF buffer budget");
            return false;
        }
        usize size = glb_bin->size();
        if (buffer_json.contains("byteLength")) {
            if (!buffer_json["byteLength"].is_number_integer()) {
                GltfError("Buffer byteLength is not a whole number");
                return false;
            }
            // The BIN chunk may be padded by up to 3 bytes past byteLength.
            const usize declared = buffer_json["byteLength"].get<usize>();
            if (declared > glb_bin->size() || glb_bin->size() - declared > 3) {
                GltfError("GLB BIN chunk (%zu bytes) does not match the buffer's byteLength (%zu)", glb_bin->size(), declared);
                return false;
            }
            size = declared;
        }
        out.borrowed = glb_bin->first(size);
        return true;
    }
    if (!buffer_json["uri"].is_string()) {
        GltfError("Buffer uri is not a string");
        return false;
    }
    std::vector<u8>& out_data = out.owned;
    std::string uri = buffer_json["uri"].get<std::string>();
    if (uri.rfind("data:", 0) == 0) {
        usize comma = uri.find(',');
        if (comma == std::string::npos) {
            GltfError("A buffer's data: uri has no comma: it should look like data:application/octet-stream;base64,<data>");
            return false;
        }
        out_data = DecodeBase64(uri.substr(comma + 1));
        return true;
    }
    if (!allow_external) {
        GltfError("The buffer \"%s\" is an external file, which a self-contained import does not read: embed it, or use a .glb", uri.c_str());
        return false;
    }
    std::string path = JoinPath(base_dir, UriDecode(uri));
    if (!fs::ReadFileBytes(path, out_data, remaining_budget)) {
        std::error_code exists_error;
        if (!stdfs::exists(path, exists_error))
            GltfError("The buffer file \"%s\" is missing: looked for %s (copy it next to the model, or re-export with the buffer embedded or as a .glb)", uri.c_str(), path.c_str());
        else if (std::error_code size_error; stdfs::file_size(path, size_error) > remaining_budget && !size_error)
            GltfError("The buffer file \"%s\" is too big: %zu bytes against the %zu left of the model's budget", uri.c_str(), static_cast<usize>(stdfs::file_size(path)), remaining_budget);
        else
            GltfError("The buffer file \"%s\" exists but could not be read (permissions, or the file is locked by another program)", uri.c_str());
        return false;
    }
    if (buffer_json.contains("byteLength")) {
        if (!buffer_json["byteLength"].is_number_integer()) {
            GltfError("Buffer byteLength is not a whole number");
            return false;
        }
        const usize declared_size = buffer_json["byteLength"].get<usize>();
        if (declared_size > remaining_budget || out_data.size() != declared_size) {
            GltfError("Referenced buffer \"%s\" is larger than its declared or allowed size", path.c_str());
            out_data.clear();
            return false;
        }
    }
    return true;
}

usize ComponentSize(int component_type) {
    switch (component_type) {
        case 5120: // BYTE
        case 5121: // UNSIGNED_BYTE
            return 1;
        case 5122: // SHORT
        case 5123: // UNSIGNED_SHORT
            return 2;
        case 5125: // UNSIGNED_INT
        case 5126: // FLOAT
            return 4;
        default:
            return 0;
    }
}

usize NumComponents(const std::string& type) {
    if (type == "SCALAR") return 1;
    if (type == "VEC2") return 2;
    if (type == "VEC3") return 3;
    if (type == "VEC4") return 4;
    if (type == "MAT4") return 16;
    return 0;
}

struct AccessorInfo {
    usize count = 0;
    usize num_components = 0;
    int component_type = 0;
    bool normalized = false;
    const u8* data = nullptr;
    usize stride = 0;
};

bool ResolveAccessor(const Json& gltf, usize accessor_index, const std::vector<GltfBuffer>& buffers,
                      AccessorInfo& out) {
    t_accessor_problem.clear();
    if (!gltf.is_object() || !gltf.contains("accessors") || !gltf["accessors"].is_array()) return AccessorProblem("the file has no \"accessors\" array");
    if (!gltf.contains("bufferViews") || !gltf["bufferViews"].is_array()) return AccessorProblem("the file has no \"bufferViews\" array");
    if (accessor_index >= gltf["accessors"].size()) return AccessorProblem("accessor %zu does not exist (the file has %zu)", accessor_index, gltf["accessors"].size());
    const Json& accessor = gltf["accessors"][accessor_index];
    if (!accessor.is_object()) return AccessorProblem("accessor %zu is not an object", accessor_index);
    out.count = accessor.value("count", static_cast<usize>(0));
    out.component_type = accessor.value("componentType", 0);
    out.normalized = accessor.value("normalized", false);
    out.num_components = NumComponents(accessor.value("type", std::string()));
    usize accessor_byte_offset = accessor.value("byteOffset", static_cast<usize>(0));

    if (!accessor.contains("bufferView")) {
        GltfError("Accessor %zu has no bufferView (sparse-only accessors are not supported)",
                          accessor_index);
        return AccessorProblem("accessor %zu has no bufferView (sparse-only accessors are not supported)", accessor_index);
    }
    usize bv_index = accessor["bufferView"].get<usize>();
    if (bv_index >= gltf["bufferViews"].size()) return AccessorProblem("accessor %zu names bufferView %zu, which does not exist (the file has %zu)", accessor_index, bv_index, gltf["bufferViews"].size());
    const Json& buffer_view = gltf["bufferViews"][bv_index];
    if (!buffer_view.is_object()) return AccessorProblem("bufferView %zu is not an object", bv_index);
    usize buffer_index = buffer_view.value("buffer", static_cast<usize>(0));
    usize bv_byte_offset = buffer_view.value("byteOffset", static_cast<usize>(0));
    usize bv_byte_length = buffer_view.value("byteLength", static_cast<usize>(0));

    usize component_size = ComponentSize(out.component_type);
    usize element_size = component_size * out.num_components;
    if (component_size == 0 || out.num_components == 0) {
        GltfError("Accessor %zu has an unrecognized componentType/type", accessor_index);
        return AccessorProblem("accessor %zu has an unrecognized componentType (%d) or type (\"%s\")", accessor_index, out.component_type, accessor.value("type", std::string()).c_str());
    }
    out.stride = buffer_view.value("byteStride", element_size);
    if (out.stride < element_size) return AccessorProblem("bufferView %zu has a byteStride of %zu, smaller than the %zu bytes of one element of accessor %zu", bv_index, out.stride, element_size, accessor_index);

    if (buffer_index >= buffers.size()) return AccessorProblem("bufferView %zu names buffer %zu, which does not exist (the file has %zu)", bv_index, buffer_index, buffers.size());
    constexpr usize max_size = std::numeric_limits<usize>::max();
    usize required_size = 0;
    if (out.count > 0) {
        const usize preceding_elements = out.count - 1;
        if (preceding_elements > (max_size - element_size) / out.stride) return AccessorProblem("accessor %zu has an impossibly large count (%zu)", accessor_index, out.count);
        required_size = preceding_elements * out.stride + element_size;
    }
    if (accessor_byte_offset > bv_byte_length || required_size > bv_byte_length - accessor_byte_offset) {
        GltfError("Accessor %zu reads past the end of its bufferView", accessor_index);
        return AccessorProblem("accessor %zu reads past the end of its bufferView (%zu elements of %zu bytes at offset %zu, in a view of %zu bytes)", accessor_index, out.count, out.stride, accessor_byte_offset, bv_byte_length);
    }
    const usize buffer_size = buffers[buffer_index].size();
    if (bv_byte_offset > buffer_size || bv_byte_length > buffer_size - bv_byte_offset) {
        GltfError("Accessor %zu references a bufferView past the end of its buffer", accessor_index);
        return AccessorProblem("accessor %zu is in bufferView %zu, which runs past the end of buffer %zu (%zu bytes at offset %zu, in a buffer of %zu)", accessor_index, bv_index, buffer_index, bv_byte_length, bv_byte_offset, buffer_size);
    }
    if (accessor_byte_offset > max_size - bv_byte_offset) return AccessorProblem("accessor %zu has an impossible byteOffset", accessor_index);
    const usize total_offset = bv_byte_offset + accessor_byte_offset;
    out.data = buffers[buffer_index].data() + total_offset;
    return true;
}

void ReadFloatN(const AccessorInfo& info, usize index, f32* out, usize n) {
    const u8* elem = info.data + index * info.stride;
    if (info.component_type == 5126) { // FLOAT
        std::memcpy(out, elem, n * sizeof(f32));
        return;
    }
    const usize component_size = ComponentSize(info.component_type);
    for (usize i = 0; i < n; ++i) {
        const u8* component = elem + i * component_size;
        f32 value = 0.0f;
        switch (info.component_type) {
            case 5120: { // BYTE
                i8 raw = 0;
                std::memcpy(&raw, component, sizeof(raw));
                if (info.normalized) value = std::max(-1.0f, static_cast<f32>(raw) / 127.0f);
                break;
            }
            case 5121: // UNSIGNED_BYTE
                if (info.normalized) value = static_cast<f32>(*component) / 255.0f;
                break;
            case 5122: { // SHORT
                i16 raw = 0;
                std::memcpy(&raw, component, sizeof(raw));
                if (info.normalized) value = std::max(-1.0f, static_cast<f32>(raw) / 32767.0f);
                break;
            }
            case 5123: { // UNSIGNED_SHORT
                u16 raw = 0;
                std::memcpy(&raw, component, sizeof(raw));
                if (info.normalized) value = static_cast<f32>(raw) / 65535.0f;
                break;
            }
            default:
                break;
        }
        out[i] = value;
    }
}

bool IsFloatOrNormalized(const AccessorInfo& info, bool allow_unsigned) {
    if (info.component_type == 5126) return true;
    if (!info.normalized) return false;
    if (allow_unsigned) return info.component_type == 5121 || info.component_type == 5123;
    return info.component_type == 5120 || info.component_type == 5122;
}

bool IsValidJoints(const AccessorInfo& info, usize vertex_count) {
    return info.count == vertex_count && info.num_components == 4 && !info.normalized &&
           (info.component_type == 5121 || info.component_type == 5123);
}

bool IsValidWeights(const AccessorInfo& info, usize vertex_count) {
    return info.count == vertex_count && info.num_components == 4 &&
           (info.component_type == 5126 ||
            (info.normalized && (info.component_type == 5121 || info.component_type == 5123)));
}

u32 ReadIndex(const AccessorInfo& info, usize index) {
    const u8* elem = info.data + index * info.stride;
    switch (info.component_type) {
        case 5121: // UNSIGNED_BYTE
            return *elem;
        case 5123: { // UNSIGNED_SHORT
            u16 value;
            std::memcpy(&value, elem, sizeof(value));
            return value;
        }
        case 5125: { // UNSIGNED_INT
            u32 value;
            std::memcpy(&value, elem, sizeof(value));
            return value;
        }
        default:
            return 0;
    }
}

Vec3 ReadVertexVector(const f32 value[3]) { return {value[0], value[1], value[2]}; }

Vec3 StableTangent(const Vec3& normal, const Vec3& tangent) {
    Vec3 orthogonal = tangent - normal * normal.Dot(tangent);
    if (orthogonal.LengthSq() <= 1e-12f) {
        const Vec3 axis = std::abs(normal.x) < 0.8f ? Vec3{1.0f, 0.0f, 0.0f} : Vec3{0.0f, 1.0f, 0.0f};
        orthogonal = axis - normal * normal.Dot(axis);
    }
    return orthogonal.Normalized();
}

void FinalizeTangents(GltfPrimitive& primitive, bool has_tangent_attribute) {
    std::vector<Vec3> tangent_sums;
    std::vector<Vec3> bitangent_sums;
    if (!has_tangent_attribute) {
        tangent_sums.resize(primitive.vertices.size());
        bitangent_sums.resize(primitive.vertices.size());
        for (usize triangle = 0; triangle + 2 < primitive.indices.size(); triangle += 3) {
            const u32 i0 = primitive.indices[triangle];
            const u32 i1 = primitive.indices[triangle + 1];
            const u32 i2 = primitive.indices[triangle + 2];
            if (i0 >= primitive.vertices.size() || i1 >= primitive.vertices.size() || i2 >= primitive.vertices.size()) continue;

            const GltfVertex& v0 = primitive.vertices[i0];
            const GltfVertex& v1 = primitive.vertices[i1];
            const GltfVertex& v2 = primitive.vertices[i2];
            const Vec3 edge1 = ReadVertexVector(v1.position) - ReadVertexVector(v0.position);
            const Vec3 edge2 = ReadVertexVector(v2.position) - ReadVertexVector(v0.position);
            const f32 du1 = v1.uv[0] - v0.uv[0];
            const f32 dv1 = v1.uv[1] - v0.uv[1];
            const f32 du2 = v2.uv[0] - v0.uv[0];
            const f32 dv2 = v2.uv[1] - v0.uv[1];
            const f32 determinant = du1 * dv2 - du2 * dv1;
            if (std::abs(determinant) <= 1e-10f) continue;

            const f32 reciprocal = 1.0f / determinant;
            const Vec3 tangent = (edge1 * dv2 - edge2 * dv1) * reciprocal;
            const Vec3 bitangent = (edge2 * du1 - edge1 * du2) * reciprocal;
            tangent_sums[i0] = tangent_sums[i0] + tangent;
            tangent_sums[i1] = tangent_sums[i1] + tangent;
            tangent_sums[i2] = tangent_sums[i2] + tangent;
            bitangent_sums[i0] = bitangent_sums[i0] + bitangent;
            bitangent_sums[i1] = bitangent_sums[i1] + bitangent;
            bitangent_sums[i2] = bitangent_sums[i2] + bitangent;
        }
    }

    for (usize i = 0; i < primitive.vertices.size(); ++i) {
        GltfVertex& vertex = primitive.vertices[i];
        Vec3 normal = ReadVertexVector(vertex.normal);
        normal = normal.LengthSq() > 1e-12f ? normal.Normalized() : Vec3{0.0f, 1.0f, 0.0f};
        const Vec3 source_tangent = has_tangent_attribute
                                        ? Vec3{vertex.tangent[0], vertex.tangent[1], vertex.tangent[2]}
                                        : tangent_sums[i];
        const Vec3 tangent = StableTangent(normal, source_tangent);
        f32 handedness = has_tangent_attribute ? vertex.tangent[3] : normal.Cross(tangent).Dot(bitangent_sums[i]);
        if (std::abs(handedness) <= 1e-8f) handedness = 1.0f;
        vertex.tangent[0] = tangent.x;
        vertex.tangent[1] = tangent.y;
        vertex.tangent[2] = tangent.z;
        vertex.tangent[3] = handedness < 0.0f ? -1.0f : 1.0f;
    }
}

// JOINTS_0 is typically UNSIGNED_BYTE or UNSIGNED_SHORT (rarely UNSIGNED_INT
// in the wild, but the spec allows only the first two) — reused ReadIndex's
// per-component decode rather than duplicating it, just applied 4 times for
// a VEC4 accessor.
void ReadU16x4(const AccessorInfo& info, usize index, std::array<u16, 4>& out) {
    const u8* elem = info.data + index * info.stride;
    usize component_size = ComponentSize(info.component_type);
    for (usize c = 0; c < 4; ++c) {
        AccessorInfo component_info = info;
        component_info.data = elem + c * component_size;
        component_info.stride = 0;
        out[c] = static_cast<u16>(ReadIndex(component_info, 0));
    }
}

// A node's local transform is either an explicit 4x4 "matrix" (glTF stores
// it column-major, 16 floats — the exact same layout aether::Mat4 itself
// uses, hence the direct memcpy) or separate TRS (translation/rotation/
// scale) fields, each defaulting per the spec to identity/zero/one when
// absent — kept as separate fields (GltfNode::translation/rotation/scale),
// not baked into a matrix here, specifically so EvaluateAnimation can later
// override individual components. glTF's TRS-to-matrix order is T * R * S
// (scale applied first, then rotate, then translate) — see
// GltfNode::LocalTransform.
void ParseNodeTRS(const Json& node_json, GltfNode& out_node) {
    if (node_json.contains("matrix") && node_json["matrix"].is_array()) {
        const Json& matrix_json = node_json["matrix"];
        f32 values[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        for (usize i = 0; i < 16 && i < matrix_json.size(); ++i) {
            if (matrix_json[i].is_number()) values[i] = matrix_json[i].get<f32>();
        }
        std::memcpy(&out_node.matrix, values, sizeof(values));
        out_node.uses_matrix = true;
        return;
    }

    if (node_json.contains("translation") && node_json["translation"].is_array() &&
        node_json["translation"].size() == 3) {
        const Json& t = node_json["translation"];
        if (t[0].is_number() && t[1].is_number() && t[2].is_number())
            out_node.translation = Vec3(t[0].get<f32>(), t[1].get<f32>(), t[2].get<f32>());
    }
    if (node_json.contains("rotation") && node_json["rotation"].is_array() && node_json["rotation"].size() == 4) {
        const Json& r = node_json["rotation"];
        if (r[0].is_number() && r[1].is_number() && r[2].is_number() && r[3].is_number())
            out_node.rotation = Quaternion(r[0].get<f32>(), r[1].get<f32>(), r[2].get<f32>(), r[3].get<f32>());
    }
    if (node_json.contains("scale") && node_json["scale"].is_array() && node_json["scale"].size() == 3) {
        const Json& s = node_json["scale"];
        if (s[0].is_number() && s[1].is_number() && s[2].is_number())
            out_node.scale = Vec3(s[0].get<f32>(), s[1].get<f32>(), s[2].get<f32>());
    }
}

// Walks `nodes` from `roots`, accumulating world = parent_world * local per
// node, and records one GltfNodeInstance per mesh-carrying node — the
// flattened result a renderer actually needs, rather than exposing the tree
// itself. Iterative (an explicit stack), not recursive, so a pathologically
// deep hierarchy can't blow the call stack. Shared by both the static bind
// pose (LoadGltf, called on GltfScene::nodes as parsed) and animation
// playback (EvaluateAnimation, called on a temporary animated copy).
void FlattenNodeInstances(const std::vector<GltfNode>& nodes, const std::vector<usize>& roots,
                           std::vector<GltfNodeInstance>& out_instances,
                           std::vector<Mat4>* out_world_transforms = nullptr) {
    out_instances.clear();
    if (out_world_transforms) out_world_transforms->assign(nodes.size(), Mat4::Identity());
    struct StackEntry {
        usize node_index;
        Mat4 parent_world;
    };
    std::vector<StackEntry> stack;
    std::vector<bool> visited(nodes.size(), false);
    for (usize root : roots) {
        stack.push_back({root, Mat4::Identity()});
    }
    while (!stack.empty()) {
        StackEntry entry = stack.back();
        stack.pop_back();
        if (entry.node_index >= nodes.size() || visited[entry.node_index]) continue;
        visited[entry.node_index] = true;
        const GltfNode& node = nodes[entry.node_index];
        Mat4 world = entry.parent_world * node.LocalTransform();
        if (out_world_transforms) (*out_world_transforms)[entry.node_index] = world;
        if (node.mesh_index >= 0) {
            out_instances.push_back({static_cast<usize>(node.mesh_index), world, node.skin_index, entry.node_index});
        }
        for (usize child : node.children) {
            stack.push_back({child, world});
        }
    }
}

// Builds GltfScene::nodes/root_nodes from the glTF's "nodes"/"scenes"
// arrays (see ParseNodeTRS for the local-transform parsing, and the
// "no scenes array" root-detection fallback this mirrors from the
// pre-animation-follow-up version of this function).
void ParseNodeHierarchy(const Json& gltf, GltfScene& out_scene) {
    if (!gltf.contains("nodes")) {
        return;
    }
    const Json& nodes_json = gltf["nodes"];
    usize node_count = nodes_json.size();

    out_scene.nodes.resize(node_count);
    std::vector<bool> is_child(node_count, false);

    for (usize i = 0; i < node_count; ++i) {
        const Json& node_json = nodes_json[i];
        GltfNode& node = out_scene.nodes[i];
        node.name = node_json.value("name", std::string{});
        ParseNodeTRS(node_json, node);
        if (node_json.contains("mesh") && node_json["mesh"].is_number_integer()) {
            node.mesh_index = node_json["mesh"].get<i32>();
        }
        if (node_json.contains("skin") && node_json["skin"].is_number_integer()) {
            node.skin_index = node_json["skin"].get<i32>();
        }
        if (node_json.contains("children") && node_json["children"].is_array()) {
            for (const auto& child_ref : node_json["children"]) {
                if (!child_ref.is_number_integer() && !child_ref.is_number_unsigned()) continue;
                usize child_index = child_ref.get<usize>();
                if (child_index < node_count) {
                    node.children.push_back(child_index);
                    is_child[child_index] = true;
                }
            }
        }
    }

    if (gltf.contains("scenes") && !gltf["scenes"].empty()) {
        usize scene_index = gltf.value("scene", static_cast<usize>(0));
        if (scene_index >= gltf["scenes"].size()) {
            scene_index = 0;
        }
        if (gltf["scenes"][scene_index].contains("nodes") && gltf["scenes"][scene_index]["nodes"].is_array()) {
            for (const auto& root_ref : gltf["scenes"][scene_index]["nodes"]) {
                if (!root_ref.is_number_integer() && !root_ref.is_number_unsigned()) continue;
                usize root_index = root_ref.get<usize>();
                if (root_index < node_count) {
                    out_scene.root_nodes.push_back(root_index);
                }
            }
        }
    } else {
        for (usize i = 0; i < node_count; ++i) {
            if (!is_child[i]) {
                out_scene.root_nodes.push_back(i);
            }
        }
    }
}

// glTF's inverseBindMatrices accessor (when present) is MAT4-typed,
// column-major, same layout as ParseNodeTRS's "matrix" case — read via
// ReadFloatN 16 components at a time rather than a dedicated MAT4 reader,
// since ReadFloatN already handles the only componentType (FLOAT) this
// accessor is ever encoded as.
void ParseSkins(const Json& gltf, const std::vector<GltfBuffer>& buffers, GltfScene& out_scene) {
    if (!gltf.contains("skins")) {
        return;
    }
    for (const auto& skin_json : gltf["skins"]) {
        GltfSkin skin;
        if (skin_json.contains("joints")) {
            for (const auto& joint_ref : skin_json["joints"]) {
                skin.joints.push_back(joint_ref.get<usize>());
            }
        }
        skin.inverse_bind_matrices.assign(skin.joints.size(), Mat4::Identity());
        if (skin_json.contains("inverseBindMatrices")) {
            AccessorInfo info;
            if (ResolveAccessor(gltf, skin_json["inverseBindMatrices"].get<usize>(), buffers, info)) {
                usize count = std::min(info.count, skin.joints.size());
                for (usize i = 0; i < count; ++i) {
                    f32 values[16];
                    ReadFloatN(info, i, values, 16);
                    std::memcpy(&skin.inverse_bind_matrices[i], values, sizeof(values));
                }
            }
        }
        out_scene.skins.push_back(std::move(skin));
    }
}

GltfAnimationPath ParseAnimationPath(const std::string& path, bool& out_supported) {
    out_supported = true;
    if (path == "translation") return GltfAnimationPath::Translation;
    if (path == "rotation") return GltfAnimationPath::Rotation;
    if (path == "scale") return GltfAnimationPath::Scale;
    out_supported = false; // "weights" (morph targets) — out of scope
    return GltfAnimationPath::Translation;
}

void ParseAnimations(const Json& gltf, const std::vector<GltfBuffer>& buffers, GltfScene& out_scene) {
    if (!gltf.contains("animations")) {
        return;
    }
    for (const auto& anim_json : gltf["animations"]) {
        if (!anim_json.contains("channels") || !anim_json.contains("samplers")) {
            continue;
        }
        GltfAnimation animation;
        animation.name = anim_json.value("name", std::string());
        const Json& samplers_json = anim_json["samplers"];

        for (const auto& channel_json : anim_json["channels"]) {
            if (!channel_json.contains("target") || !channel_json["target"].contains("node")) {
                continue; // targetless channel (e.g. a pointer extension) — out of scope
            }
            const Json& target = channel_json["target"];
            bool path_supported = false;
            GltfAnimationPath path = ParseAnimationPath(target.value("path", std::string()), path_supported);
            if (!path_supported) {
                AETHER_LOG_WARN("glTF", "Skipping animation channel with unsupported target path \"%s\"",
                                 target.value("path", std::string()).c_str());
                continue;
            }

            usize sampler_index = channel_json.value("sampler", static_cast<usize>(0));
            if (sampler_index >= samplers_json.size()) {
                continue;
            }
            const Json& sampler_json = samplers_json[sampler_index];
            std::string interpolation_str = sampler_json.value("interpolation", std::string("LINEAR"));
            if (interpolation_str == "CUBICSPLINE") {
                AETHER_LOG_WARN("glTF", "Skipping CUBICSPLINE-interpolated animation channel (unsupported)");
                continue;
            }

            AccessorInfo input_info;
            AccessorInfo output_info;
            if (!sampler_json.contains("input") || !sampler_json.contains("output") ||
                !ResolveAccessor(gltf, sampler_json["input"].get<usize>(), buffers, input_info) ||
                !ResolveAccessor(gltf, sampler_json["output"].get<usize>(), buffers, output_info)) {
                continue;
            }

            GltfAnimationChannel channel;
            channel.node_index = target["node"].get<usize>();
            channel.path = path;
            channel.interpolation =
                interpolation_str == "STEP" ? GltfAnimationInterpolation::Step : GltfAnimationInterpolation::Linear;

            const usize components = channel.ComponentsPerKey();
            if (channel.node_index >= out_scene.nodes.size() || input_info.count == 0 ||
                output_info.count != input_info.count || input_info.component_type != 5126 ||
                input_info.num_components != 1 || output_info.component_type != 5126 ||
                output_info.num_components != components) {
                AETHER_LOG_WARN("glTF", "Skipping animation channel with invalid node or accessor layout");
                continue;
            }

            channel.times.resize(input_info.count);
            bool valid_times = true;
            for (usize i = 0; i < input_info.count; ++i) {
                ReadFloatN(input_info, i, &channel.times[i], 1);
                if (!std::isfinite(channel.times[i]) ||
                    (i > 0 && channel.times[i] <= channel.times[i - 1])) {
                    valid_times = false;
                    break;
                }
            }
            if (!valid_times) {
                AETHER_LOG_WARN("glTF", "Skipping animation channel with non-finite or unordered key times");
                continue;
            }

            if (output_info.count > std::numeric_limits<usize>::max() / components) {
                AETHER_LOG_WARN("glTF", "Skipping animation channel whose value count overflows addressable memory");
                continue;
            }
            channel.values.resize(output_info.count * components);
            bool valid_values = true;
            for (usize i = 0; i < output_info.count; ++i) {
                ReadFloatN(output_info, i, &channel.values[i * components], components);
                for (usize component = 0; component < components; ++component) {
                    if (!std::isfinite(channel.values[i * components + component])) valid_values = false;
                }
            }
            if (!valid_values) {
                AETHER_LOG_WARN("glTF", "Skipping animation channel with non-finite key values");
                continue;
            }

            animation.duration = std::max(animation.duration, channel.times.back());
            animation.channels.push_back(std::move(channel));
        }

        out_scene.animations.push_back(std::move(animation));
    }
}

// Samples a channel's raw float components at `time_seconds`. Binary search
// keeps long animation tracks inexpensive while preserving STEP and LINEAR
// behavior. Shared by both Vec3 paths and the quaternion path
// (component-wise LERP + renormalize below — a standard cheap
// approximation of SLERP, accurate enough for reasonably dense keyframes,
// without the extra acos/sin SLERP needs).
void SampleChannelRaw(const GltfAnimationChannel& channel, f32 time_seconds, f32* out) {
    usize n = channel.ComponentsPerKey();
    if (channel.times.empty()) {
        for (usize i = 0; i < n; ++i) {
            out[i] = 0.0f;
        }
        return;
    }
    f32 t = std::clamp(time_seconds, channel.times.front(), channel.times.back());

    const auto upper = std::upper_bound(channel.times.begin(), channel.times.end(), t);
    const usize k = upper == channel.times.begin() ? 0 : static_cast<usize>(upper - channel.times.begin() - 1);
    const f32* v0 = &channel.values[k * n];
    if (k + 1 >= channel.times.size() || channel.interpolation == GltfAnimationInterpolation::Step) {
        for (usize i = 0; i < n; ++i) {
            out[i] = v0[i];
        }
        return;
    }
    f32 t0 = channel.times[k];
    f32 t1 = channel.times[k + 1];
    f32 alpha = (t1 > t0) ? (t - t0) / (t1 - t0) : 0.0f;
    const f32* v1 = &channel.values[(k + 1) * n];
    for (usize i = 0; i < n; ++i) {
        out[i] = v0[i] + (v1[i] - v0[i]) * alpha;
    }
}

// Applies every channel in `animation` to a working copy of `scene.nodes`
// (translation/rotation/scale only — a matrix-based node's channels, if any
// somehow exist in spec-invalid content, are simply not applied, since
// GltfNode::LocalTransform ignores TRS fields when uses_matrix is set).
void ApplyAnimationToNodes(const GltfScene& scene, const GltfAnimation& animation, f32 time_seconds,
                           std::vector<GltfNode>& animated_nodes) {
    animated_nodes = scene.nodes;
    for (const GltfAnimationChannel& channel : animation.channels) {
        if (channel.node_index >= animated_nodes.size()) {
            continue;
        }
        GltfNode& node = animated_nodes[channel.node_index];
        if (node.uses_matrix) {
            continue;
        }
        f32 values[4];
        SampleChannelRaw(channel, time_seconds, values);
        switch (channel.path) {
            case GltfAnimationPath::Translation:
                node.translation = Vec3(values[0], values[1], values[2]);
                break;
            case GltfAnimationPath::Scale:
                node.scale = Vec3(values[0], values[1], values[2]);
                break;
            case GltfAnimationPath::Rotation:
                node.rotation = Quaternion(values[0], values[1], values[2], values[3]).Normalized();
                break;
        }
    }
}

} // namespace

// Filters run after the vertex decode, in place, and only on ATTRIBUTES.
// OCTAHEDRAL (normals, tangents): stride 4 is 8-bit, stride 8 is 16-bit. The bytes stay
// normalized integers; the accessor turns them into floats.
// QUATERNION: stride 8, four 16-bit components, largest component rebuilt.
// EXPONENTIAL: stride multiple of 4. Each 32-bit slot becomes a float (8-bit exponent, 24-bit mantissa).
bool MeshoptFilterFits(usize view_index, const std::string& mode, const std::string& filter, usize stride) {
    if (filter == "NONE") return true;
    if (mode != "ATTRIBUTES") {
        GltfError("bufferView %zu EXT_meshopt_compression filter %s is only valid on ATTRIBUTES", view_index, filter.c_str());
        return false;
    }
    if (filter == "OCTAHEDRAL") {
        if (stride != 4 && stride != 8) {
            GltfError("bufferView %zu EXT_meshopt_compression OCTAHEDRAL byteStride must be 4 or 8", view_index);
            return false;
        }
        return true;
    }
    if (filter == "QUATERNION") {
        if (stride != 8) {
            GltfError("bufferView %zu EXT_meshopt_compression QUATERNION byteStride must be 8", view_index);
            return false;
        }
        return true;
    }
    if (filter == "EXPONENTIAL") {
        if (stride % 4 != 0) {
            GltfError("bufferView %zu EXT_meshopt_compression EXPONENTIAL byteStride must be a multiple of 4", view_index);
            return false;
        }
        return true;
    }
    GltfError("bufferView %zu EXT_meshopt_compression filter \"%s\" is not supported", view_index, filter.c_str());
    return false;
}

// EXT_meshopt_compression: the view's payload is a meshoptimizer blob. Decode it
// into a fresh buffer and point the view at that, so the rest of the loader
// reads plain bytes. The compressed source stays in its original buffer.
bool DecodeMeshoptViews(Json& gltf, std::vector<GltfBuffer>& buffers) {
    if (!gltf.contains("bufferViews") || !gltf["bufferViews"].is_array()) return true;
    for (usize view_index = 0; view_index < gltf["bufferViews"].size(); ++view_index) {
        Json& view = gltf["bufferViews"][view_index];
        if (!view.is_object() || !view.contains("extensions") || !view["extensions"].is_object()) continue;
        Json& extensions = view["extensions"];
        if (!extensions.contains("EXT_meshopt_compression")) continue;
        const Json& ext = extensions["EXT_meshopt_compression"];
        if (!ext.is_object()) {
            GltfError("bufferView %zu EXT_meshopt_compression is not an object", view_index);
            return false;
        }
        const std::string mode = ext.value("mode", std::string());
        const std::string filter = ext.value("filter", std::string("NONE"));
        const usize count = ext.value("count", static_cast<usize>(0));
        const usize stride = ext.value("byteStride", static_cast<usize>(0));
        const usize byte_length = ext.value("byteLength", static_cast<usize>(0));
        const usize byte_offset = ext.value("byteOffset", static_cast<usize>(0));
        const usize buffer_index = ext.value("buffer", static_cast<usize>(0));
        if (count == 0 || stride == 0 || byte_length == 0 || buffer_index >= buffers.size()) {
            GltfError("bufferView %zu EXT_meshopt_compression is missing count, byteStride, byteLength, or a valid buffer", view_index);
            return false;
        }
        if (byte_offset > buffers[buffer_index].size() || byte_length > buffers[buffer_index].size() - byte_offset) {
            GltfError("bufferView %zu EXT_meshopt_compression reads past the end of buffer %zu", view_index, buffer_index);
            return false;
        }
        if (stride != 0 && count > (std::numeric_limits<usize>::max() / stride)) {
            GltfError("bufferView %zu EXT_meshopt_compression count is too large", view_index);
            return false;
        }
        if (!MeshoptFilterFits(view_index, mode, filter, stride)) return false;
        std::vector<u8> decoded(count * stride);
        const u8* source = buffers[buffer_index].data() + byte_offset;
        int result = -1;
        if (mode == "ATTRIBUTES") {
            result = meshopt_decodeVertexBuffer(decoded.data(), count, stride, source, byte_length);
        } else if (mode == "TRIANGLES" || mode == "INDICES") {
            if (stride != 2 && stride != 4) {
                GltfError("bufferView %zu EXT_meshopt_compression %s byteStride must be 2 or 4", view_index, mode.c_str());
                return false;
            }
            result = mode == "TRIANGLES" ? meshopt_decodeIndexBuffer(decoded.data(), count, stride, source, byte_length)
                                         : meshopt_decodeIndexSequence(decoded.data(), count, stride, source, byte_length);
        } else {
            GltfError("bufferView %zu EXT_meshopt_compression mode \"%s\" is not supported", view_index, mode.c_str());
            return false;
        }
        if (result != 0) {
            GltfError("bufferView %zu EXT_meshopt_compression failed to decode", view_index);
            return false;
        }
        if (filter == "OCTAHEDRAL") {
            meshopt_decodeFilterOct(decoded.data(), count, stride);
        } else if (filter == "QUATERNION") {
            meshopt_decodeFilterQuat(decoded.data(), count, stride);
        } else if (filter == "EXPONENTIAL") {
            meshopt_decodeFilterExp(decoded.data(), count, stride);
        }
        buffers.push_back({std::move(decoded), std::nullopt});
        view["buffer"] = buffers.size() - 1;
        view["byteOffset"] = 0;
        view["byteLength"] = count * stride;
        view["byteStride"] = stride;
        extensions.erase("EXT_meshopt_compression");
        if (extensions.empty()) view.erase("extensions");
    }
    return true;
}

static bool ParseGltfText(const std::string& text, const std::string& path, bool allow_external,
                          GltfScene& out_scene, const std::span<const u8>* glb_bin = nullptr) {
    // Parsed without exceptions. A malformed document used to die inside Json::parse itself -- the trace showed the call
    // entered and never reached the catch -- so the throwing path is avoided entirely and a discarded value is the error.
    // The try/catch below still covers the type errors that value() and get<>() raise on a well-formed but wrong-typed
    // document.
    Json gltf = Json::parse(text, nullptr, /*allow_exceptions=*/false);
    if (gltf.is_discarded()) {
        if (text.find_first_not_of(" \t\r\n") == std::string::npos) {
            GltfError("Failed to parse \"%s\": the file is empty", path.c_str());
            return false;
        }
        // Where and what: the parser's own message (line and column), taken through a handler that stops at the first error and so throws nothing.
        struct ParseProbe : Json::json_sax_t {
            std::string message;
            bool null() override { return true; }
            bool boolean(bool) override { return true; }
            bool number_integer(Json::number_integer_t) override { return true; }
            bool number_unsigned(Json::number_unsigned_t) override { return true; }
            bool number_float(Json::number_float_t, const std::string&) override { return true; }
            bool string(std::string&) override { return true; }
            bool binary(Json::binary_t&) override { return true; }
            bool start_object(std::size_t) override { return true; }
            bool key(std::string&) override { return true; }
            bool end_object() override { return true; }
            bool start_array(std::size_t) override { return true; }
            bool end_array() override { return true; }
            bool parse_error(std::size_t, const std::string&, const nlohmann::detail::exception& ex) override { message = ex.what(); return false; }
        } probe;
        Json::sax_parse(text, &probe);
        GltfError("Failed to parse \"%s\": not valid JSON (%s)", path.c_str(), probe.message.empty() ? "unknown error" : probe.message.c_str());
        return false;
    }
    if (!gltf.is_object()) {
        GltfError("\"%s\" is not a glTF file: its top level is not a JSON object", path.c_str());
        return false;
    }
    {
        // glTF requires an "asset" with a version; this reads 2.x only.
        const Json* asset = gltf.contains("asset") && gltf["asset"].is_object() ? &gltf["asset"] : nullptr;
        if (asset == nullptr) {
            GltfError("\"%s\" is not a glTF 2.0 file: it has no \"asset\" object (every glTF file has one; is this a different JSON file?)", path.c_str());
            return false;
        }
        const std::string version = asset->contains("version") && (*asset)["version"].is_string() ? (*asset)["version"].get<std::string>() : std::string();
        if (version.empty()) {
            GltfError("\"%s\" has no asset.version: expected glTF 2.0", path.c_str());
            return false;
        }
        if (version[0] != '2') {
            GltfError("\"%s\" is glTF %s; this engine reads glTF 2.0 only (re-export it from your tool as glTF 2.0)", path.c_str(), version.c_str());
            return false;
        }
    }

    std::string base_dir = allow_external ? fs::ParentPath(path) : std::string();

    std::vector<GltfBuffer> buffers;
    usize buffer_budget = kMaxBufferBytes;
    if (gltf.contains("buffers")) {
        for (const auto& buffer_json : gltf["buffers"]) {
            GltfBuffer data;
            // Only the first buffer may be the GLB's BIN chunk.
            const auto* bin = buffers.empty() ? glb_bin : nullptr;
            if (!ResolveBufferData(buffer_json, base_dir, allow_external, buffer_budget, data, bin)) {
                GltfError("Failed to resolve a buffer referenced by \"%s\"", path.c_str());
                return false;
            }
            if (data.size() > buffer_budget) {
                GltfError("Buffers in \"%s\" exceed the total glTF buffer budget", path.c_str());
                return false;
            }
            buffer_budget -= data.size();
            buffers.push_back(std::move(data));
        }
    }
    if (!DecodeMeshoptViews(gltf, buffers)) return false;

    auto resolve_texture_path = [&](const Json& texture_ref) -> std::string {
        if (!texture_ref.contains("index") || !gltf.contains("textures")) {
            return {};
        }
        usize texture_index = texture_ref["index"].get<usize>();
        if (texture_index >= gltf["textures"].size()) {
            return {};
        }
        const Json& texture = gltf["textures"][texture_index];
        if (!texture.contains("source") || !gltf.contains("images")) {
            return {};
        }
        usize image_index = texture["source"].get<usize>();
        if (image_index >= gltf["images"].size()) {
            return {};
        }
        const Json& image = gltf["images"][image_index];
        if (!image.contains("uri")) {
            return {}; // embedded (bufferView-referenced or data-URI) image: out of scope
        }
        std::string uri = image["uri"].get<std::string>();
        if (uri.rfind("data:", 0) == 0) {
            return {};
        }
        return allow_external ? JoinPath(base_dir, UriDecode(uri)) : std::string();
    };

    if (gltf.contains("materials")) {
        for (const auto& material_json : gltf["materials"]) {
            GltfMaterial material;
            if (material_json.contains("pbrMetallicRoughness")) {
                const Json& pbr = material_json["pbrMetallicRoughness"];
                if (pbr.contains("baseColorFactor")) {
                    const Json& factor = pbr["baseColorFactor"];
                    // contains() says the key is there, not that it holds four numbers. A string here indexed as an array
                    // is undefined behaviour rather than a thrown type error, so it has to be checked, not caught.
                    if (!factor.is_array() || factor.size() > 4) return false;
                    for (usize i = 0; i < factor.size(); ++i) {
                        if (!factor[i].is_number()) return false;
                        material.base_color[i] = factor[i].get<f32>();
                    }
                }
                material.metallic = pbr.value("metallicFactor", 1.0f);
                material.roughness = pbr.value("roughnessFactor", 1.0f);
                if (pbr.contains("baseColorTexture")) {
                    material.base_color_texture = resolve_texture_path(pbr["baseColorTexture"]);
                }
                if (pbr.contains("metallicRoughnessTexture")) {
                    material.metallic_roughness_texture = resolve_texture_path(pbr["metallicRoughnessTexture"]);
                }
            }
            if (material_json.contains("normalTexture")) {
                material.normal_texture = resolve_texture_path(material_json["normalTexture"]);
                material.normal_scale = material_json["normalTexture"].value("scale", 1.0f);
            }
            if (material_json.contains("occlusionTexture")) {
                material.occlusion_texture = resolve_texture_path(material_json["occlusionTexture"]);
                material.occlusion_strength = material_json["occlusionTexture"].value("strength", 1.0f);
            }
            if (material_json.contains("emissiveTexture")) {
                material.emissive_texture = resolve_texture_path(material_json["emissiveTexture"]);
            }
            if (material_json.contains("emissiveFactor")) {
                const Json& factor = material_json["emissiveFactor"];
                for (usize i = 0; i < 3 && i < factor.size(); ++i) {
                    material.emissive_factor[i] = factor[i].get<f32>();
                }
            }
            const std::string alpha_mode = material_json.value("alphaMode", std::string("OPAQUE"));
            if (alpha_mode == "MASK") material.alpha_mode = MaterialAlphaMode::Mask;
            else if (alpha_mode == "BLEND") material.alpha_mode = MaterialAlphaMode::Blend;
            material.alpha_cutoff = material_json.value("alphaCutoff", 0.5f);
            if (const auto it = material_json.find("doubleSided"); it != material_json.end() && it->is_boolean()) material.double_sided = it->get<bool>();
            if (material_json.contains("extensions") && material_json["extensions"].is_object()) {
                const Json& extensions = material_json["extensions"];
                const auto object_of = [&](const char* name) -> const Json* {
                    const auto it = extensions.find(name);
                    return it != extensions.end() && it->is_object() ? &*it : nullptr;
                };
                if (const Json* strength = object_of("KHR_materials_emissive_strength")) {
                    const auto it = strength->find("emissiveStrength");
                    if (it != strength->end() && it->is_number()) material.emissive_strength = std::max(it->get<f32>(), 0.0f);
                }
                if (const Json* coat = object_of("KHR_materials_clearcoat")) {
                    material.clear_coat = coat->value("clearcoatFactor", 0.0f);
                    material.clear_coat_roughness = coat->value("clearcoatRoughnessFactor", 0.0f);
                }
                if (const Json* sheen = object_of("KHR_materials_sheen")) {
                    if (sheen->contains("sheenColorFactor") && (*sheen)["sheenColorFactor"].is_array()) {
                        const Json& color = (*sheen)["sheenColorFactor"];
                        for (usize i = 0; i < 3 && i < color.size(); ++i) material.sheen_color[i] = color[i].get<f32>();
                    }
                    material.sheen_roughness = sheen->value("sheenRoughnessFactor", 0.0f);
                }
                if (object_of("AETHER_materials_water") != nullptr) material.water = true;
                if (const Json* wind = object_of("AETHER_materials_wind")) {
                    const auto it = wind->find("strength");
                    const f32 strength = it != wind->end() && it->is_number() ? it->get<f32>() : 0.1f;
                    material.wind = std::isfinite(strength) ? std::clamp(strength, 0.0f, 0.3f) : 0.0f;
                }
                if (const Json* detail = object_of("AETHER_materials_detail")) {
                    const auto it = detail->find("strength");
                    const f32 strength = it != detail->end() && it->is_number() ? it->get<f32>() : 0.6f;
                    material.detail = std::isfinite(strength) ? std::clamp(strength, 0.0f, 1.0f) : 0.0f;
                }
                if (const Json* hair = object_of("AETHER_materials_hair")) {
                    material.hair = true;
                    material.hair_shift = hair->value("hairShift", 0.0f);
                    material.hair_secondary_shift = hair->value("hairSecondaryShift", 0.0f);
                    if (hair->contains("hairTint") && (*hair)["hairTint"].is_array()) {
                        const Json& tint = (*hair)["hairTint"];
                        for (usize i = 0; i < 3 && i < tint.size(); ++i) material.hair_tint[i] = tint[i].get<f32>();
                    }
                }
                if (const Json* anisotropy = object_of("KHR_materials_anisotropy")) {
                    material.anisotropy_strength = anisotropy->value("anisotropyStrength", 0.0f);
                    material.anisotropy_rotation = anisotropy->value("anisotropyRotation", 0.0f);
                }
            }
            out_scene.materials.push_back(material);
        }
    }

    if (gltf.contains("meshes")) {
        usize mesh_number = 0;
        for (const auto& mesh_json : gltf["meshes"]) {
            const usize this_mesh = mesh_number++;
            GltfMesh mesh;
            const std::string mesh_name = mesh_json.is_object() && mesh_json.contains("name") && mesh_json["name"].is_string() ? mesh_json["name"].get<std::string>() : std::string();
            const std::string mesh_label = "mesh " + std::to_string(this_mesh) + (mesh_name.empty() ? std::string() : " \"" + mesh_name + "\"");
            if (!mesh_json.contains("primitives")) {
                SceneWarning(out_scene, "%s has no \"primitives\": nothing to draw", mesh_label.c_str());
                out_scene.meshes.push_back(std::move(mesh));
                continue;
            }
            if (mesh_json["primitives"].is_array() && mesh_json["primitives"].empty()) SceneWarning(out_scene, "%s has an empty \"primitives\" list: nothing to draw", mesh_label.c_str());
            usize primitive_number = 0;
            for (const auto& prim_json : mesh_json["primitives"]) {
                const std::string label = mesh_label + " primitive " + std::to_string(primitive_number++);
                int mode = prim_json.value("mode", 4);
                if (mode != 4) { // 4 == TRIANGLES; fans/strips/points/lines out of scope
                    SceneWarning(out_scene, "%s skipped: draw mode %d is not supported (triangle lists only; re-export with triangles)", label.c_str(), mode);
                    continue;
                }
                if (!prim_json.contains("attributes") || !prim_json["attributes"].contains("POSITION")) {
                    SceneWarning(out_scene, "%s skipped: it has no POSITION attribute", label.c_str());
                    continue;
                }
                const Json& attributes = prim_json["attributes"];

                AccessorInfo position_info;
                if (!ResolveAccessor(gltf, attributes["POSITION"].get<usize>(), buffers, position_info)) {
                    SceneWarning(out_scene, "%s skipped: POSITION unusable (%s)", label.c_str(), t_accessor_problem.empty() ? "unknown reason" : t_accessor_problem.c_str());
                    continue;
                }

                // An optional attribute that is there but unusable is dropped, and said so (the mesh then draws without it).
                auto optional_attribute = [&](const char* name, usize components, bool allow_unsigned, AccessorInfo& info) {
                    if (!attributes.contains(name)) return false;
                    if (!ResolveAccessor(gltf, attributes[name].get<usize>(), buffers, info)) {
                        SceneWarning(out_scene, "%s: %s ignored (%s)", label.c_str(), name, t_accessor_problem.empty() ? "unknown reason" : t_accessor_problem.c_str());
                        return false;
                    }
                    if (info.num_components != components || !IsFloatOrNormalized(info, allow_unsigned)) {
                        SceneWarning(out_scene, "%s: %s ignored (it needs %zu %s components, and has %zu of type %d%s)", label.c_str(), name, components,
                                     allow_unsigned ? "float or normalized integer" : "float or normalized signed integer", info.num_components, info.component_type, info.normalized ? " (normalized)" : "");
                        return false;
                    }
                    if (info.count != position_info.count) {
                        SceneWarning(out_scene, "%s: %s ignored (it has %zu entries for %zu positions)", label.c_str(), name, info.count, position_info.count);
                        return false;
                    }
                    return true;
                };
                AccessorInfo normal_info;
                bool has_normal = optional_attribute("NORMAL", 3, false, normal_info);
                if (!has_normal && !attributes.contains("NORMAL")) SceneWarning(out_scene, "%s has no NORMAL attribute: it is lit as if it faced up (export normals, or smooth it in your tool)", label.c_str());

                AccessorInfo uv_info;
                bool has_uv = optional_attribute("TEXCOORD_0", 2, true, uv_info);

                AccessorInfo tangent_info;
                const bool has_tangent_attribute = optional_attribute("TANGENT", 4, false, tangent_info);

                AccessorInfo joints_info;
                AccessorInfo weights_info;
                bool has_skinning = attributes.contains("JOINTS_0") && attributes.contains("WEIGHTS_0") &&
                                    ResolveAccessor(gltf, attributes["JOINTS_0"].get<usize>(), buffers, joints_info) &&
                                    ResolveAccessor(gltf, attributes["WEIGHTS_0"].get<usize>(), buffers, weights_info) &&
                                    IsValidJoints(joints_info, position_info.count) &&
                                    IsValidWeights(weights_info, position_info.count);
                if (!has_skinning && (attributes.contains("JOINTS_0") || attributes.contains("WEIGHTS_0")))
                    SceneWarning(out_scene, "%s: skinning ignored (JOINTS_0 and WEIGHTS_0 must both be there, one entry per position, joints 4 unsigned byte or short, weights 4 float or normalized): it draws unposed", label.c_str());

                GltfPrimitive primitive;
                primitive.vertices.resize(position_info.count);
                if (has_skinning) {
                    primitive.joint_indices.resize(position_info.count);
                    primitive.joint_weights.resize(position_info.count);
                }
                for (usize i = 0; i < position_info.count; ++i) {
                    ReadFloatN(position_info, i, primitive.vertices[i].position, 3);
                    if (has_normal) {
                        ReadFloatN(normal_info, i, primitive.vertices[i].normal, 3);
                        // gltfpack's octahedral normals are VEC3 snorm with byteStride 4 (8-bit) or 8
                        // (16-bit): the same projection as aether::OctEncodeDirect, stored for the
                        // meshopt filter. The extra component is padding. The lattice point is not
                        // unit length, so renormalize. Best-fit encoding lives in octahedral.h.
                        if (normal_info.normalized) {
                            f32* n = primitive.vertices[i].normal;
                            const f32 len = std::sqrt(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
                            if (len > 1e-8f) {
                                n[0] /= len;
                                n[1] /= len;
                                n[2] /= len;
                            }
                        }
                    } else {
                        primitive.vertices[i].normal[0] = 0.0f;
                        primitive.vertices[i].normal[1] = 1.0f;
                        primitive.vertices[i].normal[2] = 0.0f;
                    }
                    if (has_uv) {
                        ReadFloatN(uv_info, i, primitive.vertices[i].uv, 2);
                    } else {
                        primitive.vertices[i].uv[0] = 0.0f;
                        primitive.vertices[i].uv[1] = 0.0f;
                    }
                    if (has_tangent_attribute) {
                        ReadFloatN(tangent_info, i, primitive.vertices[i].tangent, 4);
                    }
                    if (has_skinning) {
                        ReadU16x4(joints_info, i, primitive.joint_indices[i]);
                        ReadFloatN(weights_info, i, primitive.joint_weights[i].data(), 4);
                    }
                }

                if (prim_json.contains("indices")) {
                    AccessorInfo index_info;
                    if (ResolveAccessor(gltf, prim_json["indices"].get<usize>(), buffers, index_info)) {
                        primitive.indices.resize(index_info.count);
                        for (usize i = 0; i < index_info.count; ++i) {
                            primitive.indices[i] = ReadIndex(index_info, i);
                        }
                    }
                } else {
                    primitive.indices.resize(position_info.count);
                    for (usize i = 0; i < position_info.count; ++i) {
                        primitive.indices[i] = static_cast<u32>(i);
                    }
                }

                FinalizeTangents(primitive, has_tangent_attribute);

                primitive.material_index = prim_json.value("material", -1);
                mesh.primitives.push_back(std::move(primitive));
            }
            out_scene.meshes.push_back(std::move(mesh));
        }
    }

    ParseNodeHierarchy(gltf, out_scene);
    FlattenNodeInstances(out_scene.nodes, out_scene.root_nodes, out_scene.node_instances);
    ParseSkins(gltf, buffers, out_scene);
    ParseAnimations(gltf, buffers, out_scene);

    AETHER_LOG_INFO("glTF",
                     "Loaded \"%s\": %zu mesh(es), %zu material(s), %zu node instance(s), %zu skin(s), "
                     "%zu animation(s)",
                     path.c_str(), out_scene.meshes.size(), out_scene.materials.size(),
                     out_scene.node_instances.size(), out_scene.skins.size(), out_scene.animations.size());
    return true;
}

bool GltfMaterial::HasSurfaceExtension() const {
    return clear_coat > 0.0f || sheen_color[0] > 0.0f || sheen_color[1] > 0.0f || sheen_color[2] > 0.0f || anisotropy_strength > 0.0f || hair;
}

void PackSurfaceExtension(const GltfMaterial& material, u8 texels[8]) {
    const auto byte = [](f32 value) {
        // NaN fails both comparisons and packs as 0.
        const f32 clamped = value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f;
        return static_cast<u8>(clamped * 255.0f + 0.5f);
    };
    constexpr f32 kTwoPi = 6.28318530718f;
    f32 turns = material.anisotropy_rotation / kTwoPi;
    turns -= std::floor(turns); // any angle, wrapped into 0..1
    texels[0] = byte(material.clear_coat);
    texels[1] = byte(material.clear_coat_roughness);
    texels[2] = byte(material.sheen_roughness);
    texels[3] = byte(material.anisotropy_strength);
    texels[4] = byte(material.sheen_color[0]);
    texels[5] = byte(material.sheen_color[1]);
    texels[6] = byte(material.sheen_color[2]);
    texels[7] = byte(turns);
}

void PackHairExtension(const GltfMaterial& material, u8 texels[8]) {
    const auto byte = [](f32 value) {
        const f32 clamped = value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f; // NaN packs as 0
        return static_cast<u8>(clamped * 255.0f + 0.5f);
    };
    texels[0] = byte(material.hair_shift + 0.5f);
    texels[1] = byte(material.hair_secondary_shift + 0.5f);
    texels[2] = byte(material.hair_tint[0]);
    texels[3] = byte(material.hair_tint[1]);
    texels[4] = byte(material.hair_tint[2]);
    texels[5] = texels[6] = texels[7] = 0;
}

bool LoadGltf(const std::string& path, GltfScene& out_scene, std::string* error) {
    t_first_error.clear();
    const bool ok = LoadGltf(path, out_scene);
    if (!ok && error != nullptr) *error = t_first_error.empty() ? "Couldn't load the glTF file" : t_first_error;
    t_first_error.clear();
    return ok;
}

bool LoadGltf(const std::string& path, GltfScene& out_scene) {
    std::vector<u8> bytes;
    // A .gltf is JSON alone; a .glb carries its buffer too, so it may be as large as both budgets.
    if (!fs::ReadFileBytes(path, bytes, kMaxJsonBytes + kMaxBufferBytes + 64)) {
        GltfError("Failed to read \"%s\" or file is too large", path.c_str());
        return false;
    }
    const bool glb = IsGlb(bytes);
    if (!glb && bytes.size() > kMaxJsonBytes) {
        GltfError("\"%s\" is larger than the %zu-byte glTF JSON limit", path.c_str(), kMaxJsonBytes);
        return false;
    }
    std::string text;
    std::vector<u8> bin;
    bool has_bin = false;
    if (glb) {
        if (!CopyGlbChunks(bytes, text, bin, has_bin)) return false;
        bytes.clear();
        bytes.shrink_to_fit();
    } else if (!bytes.empty()) {
        text.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    }
    // The file path and the byte count, because a fatal signal inside this function has been reproducible without a stack:
    // these two lines say whether it dies reading the file, building the text, or parsing it.
    AETHER_LOG_INFO("glTF", "LoadGltf \"%s\": read %zu byte(s)%s", path.c_str(), glb ? text.size() + bin.size() : text.size(),
                    glb ? " (GLB)" : "");
    GltfScene scene;
    try {
        const std::span<const u8> bin_view = bin;
        if (!ParseGltfText(text, path, true, scene, has_bin ? &bin_view : nullptr)) return false;
    } catch (const std::exception& e) {
        GltfError("Malformed \"%s\": %s", path.c_str(), e.what());
        return false;
    }
    out_scene = std::move(scene);
    AETHER_LOG_INFO("glTF", "LoadGltf \"%s\": parsed", path.c_str());
    return true;
}

bool ViewGlbChunks(std::span<const u8> bytes, std::string& json, std::span<const u8>& bin) {
    bool has_bin = false;
    if (SplitGlb(bytes, json, bin, has_bin)) return true;
    json.clear();
    bin = {};
    return false;
}

bool ReadGlbChunks(std::span<const u8> bytes, std::string& json, std::vector<u8>& bin) {
    bool has_bin = false;
    bin.clear();
    return CopyGlbChunks(bytes, json, bin, has_bin);
}

bool LoadGltfFromMemory(std::span<const u8> json, GltfScene& out_scene, std::string* error) {
    t_first_error.clear();
    const bool ok = LoadGltfFromMemory(json, out_scene);
    if (!ok && error != nullptr) {
        if (!t_first_error.empty()) *error = t_first_error;
        else if (json.empty()) *error = "the document is empty";
        else if (json.size() > kMaxJsonBytes) *error = "the document is larger than the glTF JSON limit";
        else *error = "Couldn't load the self-contained glTF document";
    }
    t_first_error.clear();
    return ok;
}

bool LoadGltfFromMemory(std::span<const u8> json, GltfScene& out_scene) {
    std::string text;
    // All accessors are resolved before returning an owning GltfScene,
    // so the BIN needs no allocation or copy in this memory entry point.
    std::span<const u8> bin;
    bool has_bin = false;
    if (IsGlb(json)) {
        if (!SplitGlb(json, text, bin, has_bin)) return false;
    } else {
        if (json.empty() || json.size() > kMaxJsonBytes) return false;
        text.assign(reinterpret_cast<const char*>(json.data()), json.size());
    }
    GltfScene scene;
    try {
        if (!ParseGltfText(text, "<memory>", false, scene, has_bin ? &bin : nullptr)) return false;
    } catch (const std::exception&) {
        return false;
    }
    out_scene = std::move(scene);
    return true;
}

void EvaluateAnimation(const GltfScene& scene, const GltfAnimation& animation, f32 time_seconds,
                        std::vector<GltfNodeInstance>& out_node_instances) {
    std::vector<GltfNode> animated_nodes;
    ApplyAnimationToNodes(scene, animation, time_seconds, animated_nodes);
    FlattenNodeInstances(animated_nodes, scene.root_nodes, out_node_instances);
}

void EvaluateAnimationPose(const GltfScene& scene, const GltfAnimation& animation, f32 time_seconds,
                            GltfAnimationPose& out_pose) {
    ApplyAnimationToNodes(scene, animation, time_seconds, out_pose.animated_nodes);
    FlattenNodeInstances(out_pose.animated_nodes, scene.root_nodes, out_pose.node_instances,
                         &out_pose.node_world_transforms);
}

void ComputeSkinMatrices(const GltfAnimationPose& pose, const GltfSkin& skin,
                          std::vector<Mat4>& out_matrices, i32 mesh_node_index) {
    Mat4 inverse_mesh_world = Mat4::Identity();
    if (mesh_node_index >= 0) {
        const usize mesh_node = static_cast<usize>(mesh_node_index);
        if (mesh_node >= pose.node_world_transforms.size() ||
            !pose.node_world_transforms[mesh_node].TryInverse(inverse_mesh_world)) {
            out_matrices.clear();
            return;
        }
    }

    out_matrices.resize(skin.joints.size());
    for (usize k = 0; k < skin.joints.size(); ++k) {
        usize joint_node = skin.joints[k];
        Mat4 joint_world = joint_node < pose.node_world_transforms.size()
                               ? pose.node_world_transforms[joint_node]
                               : Mat4::Identity();
        const Mat4 inverse_bind = k < skin.inverse_bind_matrices.size() ? skin.inverse_bind_matrices[k] : Mat4::Identity();
        out_matrices[k] = inverse_mesh_world * joint_world * inverse_bind;
    }
}

void ComputeSkinMatrices(const GltfScene& scene, const GltfAnimation* animation, f32 time_seconds,
                          const GltfSkin& skin, std::vector<Mat4>& out_matrices, i32 mesh_node_index) {
    GltfAnimationPose pose;
    if (animation) {
        EvaluateAnimationPose(scene, *animation, time_seconds, pose);
    } else {
        pose.animated_nodes = scene.nodes;
        FlattenNodeInstances(pose.animated_nodes, scene.root_nodes, pose.node_instances,
                             &pose.node_world_transforms);
    }
    ComputeSkinMatrices(pose, skin, out_matrices, mesh_node_index);
}

} // namespace aether::assets
