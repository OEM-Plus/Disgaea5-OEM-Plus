// Which data of a draw holds its transforms: the matrices in a vertex shader's constant buffers (from the shader's
// own reflection data, RDEF) and the clip-space positions of CPU-built vertices (input layout + input signature).

#include <cstring>

#include "core/log.h"
#include "framegen/fg_internal.h"
#include "render/shader_catalog.h"

namespace nr::fg {
namespace {

// {8E1A47C3-5B20-4F6E-9D71-0C3B6A2E5D18}: pointer to our ShaderInfo / LayoutInfo on the game's object.
constexpr GUID kInfoGuid = {0x8e1a47c3, 0x5b20, 0x4f6e, {0x9d, 0x71, 0x0c, 0x3b, 0x6a, 0x2e, 0x5d, 0x18}};

template <class T>
T Read(const uint8_t* p, size_t at) {
  T v;
  memcpy(&v, p + at, sizeof(T));
  return v;
}

const char* Str(const uint8_t* chunk, size_t size, uint32_t at) {
  if (at >= size) return "";
  const void* end = memchr(chunk + at, 0, size - at);
  return end ? reinterpret_cast<const char*>(chunk + at) : "";
}

// The chunk `fourcc` of a DXBC container (null if none).
const uint8_t* FindChunk(const uint8_t* blob, size_t size, const char* fourcc, uint32_t* chunk_size) {
  if (size < 32 || memcmp(blob, "DXBC", 4) != 0) return nullptr;
  const uint32_t count = Read<uint32_t>(blob, 28);
  for (uint32_t i = 0; i < count && 32 + 4 * i + 4 <= size; ++i) {
    const uint32_t off = Read<uint32_t>(blob, 32 + 4 * i);
    if (off + 8 > size) continue;
    if (memcmp(blob + off, fourcc, 4) == 0) {
      *chunk_size = Read<uint32_t>(blob, off + 4);
      if (off + 8 + *chunk_size > size) return nullptr;
      return blob + off + 8;
    }
  }
  return nullptr;
}

void Attach(ID3D11DeviceChild* object, const void* info) {
  object->SetPrivateData(kInfoGuid, sizeof(info), &info);
}

const void* Lookup(ID3D11DeviceChild* object) {
  if (!object) return nullptr;
  const void* info = nullptr;
  UINT size = sizeof(info);
  if (FAILED(object->GetPrivateData(kInfoGuid, &size, &info)) || size != sizeof(info)) return nullptr;
  return info;
}

UINT FormatBytes(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT:
    case DXGI_FORMAT_R32G32B32A32_UINT:
    case DXGI_FORMAT_R32G32B32A32_SINT:
      return 16;
    case DXGI_FORMAT_R32G32B32_FLOAT:
    case DXGI_FORMAT_R32G32B32_UINT:
    case DXGI_FORMAT_R32G32B32_SINT:
      return 12;
    case DXGI_FORMAT_R32G32_FLOAT:
    case DXGI_FORMAT_R32G32_UINT:
    case DXGI_FORMAT_R32G32_SINT:
    case DXGI_FORMAT_R16G16B16A16_FLOAT:
    case DXGI_FORMAT_R16G16B16A16_UNORM:
    case DXGI_FORMAT_R16G16B16A16_SNORM:
    case DXGI_FORMAT_R16G16B16A16_UINT:
    case DXGI_FORMAT_R16G16B16A16_SINT:
      return 8;
    case DXGI_FORMAT_R32_FLOAT:
    case DXGI_FORMAT_R32_UINT:
    case DXGI_FORMAT_R32_SINT:
    case DXGI_FORMAT_R8G8B8A8_UNORM:
    case DXGI_FORMAT_R8G8B8A8_SNORM:
    case DXGI_FORMAT_R8G8B8A8_UINT:
    case DXGI_FORMAT_R8G8B8A8_SINT:
    case DXGI_FORMAT_B8G8R8A8_UNORM:
    case DXGI_FORMAT_R16G16_FLOAT:
    case DXGI_FORMAT_R16G16_UNORM:
    case DXGI_FORMAT_R16G16_SNORM:
    case DXGI_FORMAT_R16G16_UINT:
    case DXGI_FORMAT_R16G16_SINT:
    case DXGI_FORMAT_R10G10B10A2_UNORM:
      return 4;
    case DXGI_FORMAT_R16_FLOAT:
    case DXGI_FORMAT_R16_UNORM:
    case DXGI_FORMAT_R16_UINT:
      return 2;
    default:
      return 0;
  }
}

uint8_t FloatCount(DXGI_FORMAT f) {
  switch (f) {
    case DXGI_FORMAT_R32G32B32A32_FLOAT: return 4;
    case DXGI_FORMAT_R32G32B32_FLOAT: return 3;
    case DXGI_FORMAT_R32G32_FLOAT: return 2;
    default: return 0;
  }
}

}  // namespace

void OnVertexShader(ID3D11VertexShader* shader, const void* bytecode, size_t size) {
  if (!shader || !bytecode) return;
  const auto* blob = static_cast<const uint8_t*>(bytecode);
  auto* info = new ShaderInfo;
  info->hash = shaders::HashOf(shader);

  uint32_t rsize = 0;
  const uint8_t* rdef = FindChunk(blob, size, "RDEF", &rsize);
  uint32_t cb_count = 0;
  if (rdef && rsize >= 28) {
    cb_count = Read<uint32_t>(rdef, 0);
    const uint32_t cb_off = Read<uint32_t>(rdef, 4);
    const uint32_t bind_count = Read<uint32_t>(rdef, 8);
    const uint32_t bind_off = Read<uint32_t>(rdef, 12);
    const uint8_t major = rdef[17];
    const uint32_t var_stride = major >= 5 ? 40 : 24;
    for (uint32_t i = 0; i < cb_count && cb_off + 24 * (i + 1) <= rsize; ++i) {
      const uint8_t* cb = rdef + cb_off + 24 * i;
      const char* cb_name = Str(rdef, rsize, Read<uint32_t>(cb, 0));
      const uint32_t var_count = Read<uint32_t>(cb, 4);
      const uint32_t var_off = Read<uint32_t>(cb, 8);
      // The cbuffer's slot: the binding of the same name.
      int slot = -1;
      for (uint32_t b = 0; b < bind_count && bind_off + 32 * (b + 1) <= rsize; ++b) {
        const uint8_t* bind = rdef + bind_off + 32 * b;
        if (Read<uint32_t>(bind, 4) != 0 /* D3D_SIT_CBUFFER */) continue;
        if (strcmp(Str(rdef, rsize, Read<uint32_t>(bind, 0)), cb_name) == 0) slot = static_cast<int>(Read<uint32_t>(bind, 20));
      }
      if (slot < 0 || slot >= kMaxCbSlots) continue;
      for (uint32_t v = 0; v < var_count && var_off + var_stride * (v + 1) <= rsize; ++v) {
        const uint8_t* var = rdef + var_off + var_stride * v;
        const uint32_t start = Read<uint32_t>(var, 4);
        const uint32_t vsize = Read<uint32_t>(var, 8);
        const uint32_t flags = Read<uint32_t>(var, 12);
        const uint32_t type_off = Read<uint32_t>(var, 16);
        if (type_off + 12 > rsize) continue;
        const uint16_t cls = Read<uint16_t>(rdef, type_off);
        const uint16_t rows = Read<uint16_t>(rdef, type_off + 4);
        const uint16_t cols = Read<uint16_t>(rdef, type_off + 6);
        const bool used = (flags & 2) != 0;  // D3D_SVF_USED
        const bool matrix = (cls == 2 || cls == 3) && rows >= 3 && cols >= 3 && rows <= 4 && cols <= 4;
        if (!matrix || !used || vsize < 48 || vsize > 4096) continue;
        const uint8_t n = info->range_count[slot];
        if (n >= kMaxRanges) continue;
        info->ranges[slot][n] = {static_cast<uint16_t>(start), static_cast<uint16_t>(vsize / 4)};
        info->range_count[slot] = n + 1;
        NR_DEBUG("fg: vs %016llx: %s.%s (b%d +%u, %u bytes) is a transform", static_cast<unsigned long long>(info->hash),
                 cb_name, Str(rdef, rsize, Read<uint32_t>(var, 0)), slot, start, vsize);
      }
    }
  }

  uint32_t isize = 0;
  const uint8_t* isgn = FindChunk(blob, size, "ISGN", &isize);
  if (isgn && isize >= 8 && cb_count == 0) {
    const uint32_t n = Read<uint32_t>(isgn, 0);
    for (uint32_t i = 0; i < n && 8 + 24 * (i + 1) <= isize; ++i) {
      const uint8_t* e = isgn + 8 + 24 * i;
      const char* name = Str(isgn, isize, Read<uint32_t>(e, 0));
      const uint32_t index = Read<uint32_t>(e, 4);
      const uint8_t mask = e[20];
      if (_stricmp(name, "POSITION") == 0 && index == 0 && mask == 0xF) info->clip_space = true;
    }
  }

  int ranges = 0;
  for (int s = 0; s < kMaxCbSlots; ++s) ranges += info->range_count[s];
  NR_INFO("fg: vertex shader %016llx: %d transform range(s)%s", static_cast<unsigned long long>(info->hash), ranges,
          info->clip_space ? ", clip-space vertices (CPU-built)" : "");
  Attach(shader, info);
}

void OnInputLayout(ID3D11InputLayout* layout, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count) {
  if (!layout || !elements) return;
  auto* info = new LayoutInfo;
  UINT next[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT] = {};
  bool known[D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT];
  for (bool& k : known) k = true;
  for (UINT i = 0; i < count; ++i) {
    const D3D11_INPUT_ELEMENT_DESC& e = elements[i];
    if (e.InputSlot >= D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT) continue;
    UINT offset = e.AlignedByteOffset;
    if (offset == D3D11_APPEND_ALIGNED_ELEMENT) {
      if (!known[e.InputSlot]) continue;
      offset = next[e.InputSlot];
    }
    const UINT bytes = FormatBytes(e.Format);
    if (bytes == 0) known[e.InputSlot] = false;
    next[e.InputSlot] = offset + bytes;
    if (!e.SemanticName || e.SemanticIndex != 0 || e.InputSlotClass != D3D11_INPUT_PER_VERTEX_DATA) continue;
    if (_stricmp(e.SemanticName, "POSITION") == 0) {
      info->pos_slot = static_cast<int8_t>(e.InputSlot);
      info->pos_offset = static_cast<uint16_t>(offset);
      info->pos_floats = FloatCount(e.Format);
    } else if (_stricmp(e.SemanticName, "TEXCOORD") == 0) {
      info->uv_slot = static_cast<int8_t>(e.InputSlot);
      info->uv_offset = static_cast<uint16_t>(offset);
      info->uv_floats = FloatCount(e.Format);
    }
  }
  Attach(layout, info);
}

const ShaderInfo* InfoOf(ID3D11VertexShader* shader) { return static_cast<const ShaderInfo*>(Lookup(shader)); }
const LayoutInfo* InfoOf(ID3D11InputLayout* layout) { return static_cast<const LayoutInfo*>(Lookup(layout)); }

}  // namespace nr::fg
