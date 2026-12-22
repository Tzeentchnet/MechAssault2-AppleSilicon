/* A texture pack replacement after its checksum matched (kit/source/runtime/src/kernel/nv2a_texture_pack.cpp
 * read_verified + create_gpu): the BC7 block check, the volume channel swap, then DirectXTex's DDS loader creating
 * the texture on a WARP device and the size checks. Input: byte 0 bit 0 = volume resource, then the DDS file. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <wrl/client.h>
#include "vendor/directxtex/DDSTextureLoader11.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include "fuzz_common.h"
using Microsoft::WRL::ComPtr;

#include "slice0.inc"

static ID3D11Device *device()
{
    static ID3D11Device *d;
    if (!d) {
        D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, &want, 1, D3D11_SDK_VERSION, &d, nullptr, nullptr))) {
            fprintf(stderr, "no WARP device\n"); exit(3);
        }
    }
    return d;
}
static int fuzz_one(const uint8_t *data, size_t size)
{
    if (size < 1) return 0;
    const bool volume = data[0] & 1;
    std::vector<uint8_t> bytes(data + 1, data + size);
    /* read_verified after the checksum */
    if (bytes.size() >= 148 && word(bytes, 84) == 0x30315844 && (word(bytes, 128) == 98 || word(bytes, 128) == 99))
        for (size_t block = 148; block < bytes.size(); block += 16) if (!bytes[block]) return 0;
    if (volume) volume_rgba(bytes);
    ComPtr<ID3D11Resource> resource;
    HRESULT hr = DirectX::CreateDDSTextureFromMemoryEx(device(), bytes.data(), bytes.size(), 0, D3D11_USAGE_IMMUTABLE,
        D3D11_BIND_SHADER_RESOURCE, 0, 0, DirectX::DDS_LOADER_IGNORE_SRGB, &resource, nullptr);
    if (FAILED(hr)) return 0;
    D3D11_RESOURCE_DIMENSION kind; resource->GetType(&kind);
    if (kind == D3D11_RESOURCE_DIMENSION_TEXTURE3D) { D3D11_TEXTURE3D_DESC d; ComPtr<ID3D11Texture3D> t; resource.As(&t); t->GetDesc(&d); }
    else if (kind == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC d; ComPtr<ID3D11Texture2D> t; resource.As(&t); t->GetDesc(&d); }
    return 0;
}
