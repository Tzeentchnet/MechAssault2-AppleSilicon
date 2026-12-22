/* The shader cache readers (kit/source/runtime/src/kernel/nv2a_shader_cache.c): pc_assets\shader-seed.pack
 * (open_seed, seed_find, the blob check) and a cached .vsc/.psc file (read_blob); a blob that passes is created on
 * a WARP device, as the renderer would. Input: a seed pack ("NV2ASED1"...), or byte 0 (bit 0: pixel shader) and
 * a cache file. */
#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <d3d11shader.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include "fuzz_common.h"

static const char *xbox_log_path(const char *path, char *out, size_t size) { snprintf(out, size, "%s", path); return out; }

#include "slice0.inc"

static ID3D11Device *g_dev;
/* Branches on what the reflection reports: coverage feedback from inside d3dcompiler, which is not instrumented. */
static volatile unsigned g_sink;
static void features(ID3DBlob *code)
{
    ID3D11ShaderReflection *r = NULL; D3D11_SHADER_DESC d; memset(&d, 0, sizeof d);
    if (FAILED(D3DReflect(ID3D10Blob_GetBufferPointer(code), ID3D10Blob_GetBufferSize(code), &IID_ID3D11ShaderReflection, (void **)&r))) return;
    if (SUCCEEDED(r->lpVtbl->GetDesc(r, &d))) {
        unsigned v[6] = {d.InputParameters, d.OutputParameters, d.ConstantBuffers, d.BoundResources, d.InstructionCount / 16, d.TempRegisterCount};
        for (int i = 0; i < 6; i++) switch (v[i] > 15 ? 15 : v[i]) {
            case 0: g_sink += 1; break; case 1: g_sink += 2; break; case 2: g_sink += 3; break; case 3: g_sink += 4; break;
            case 4: g_sink += 5; break; case 5: g_sink += 6; break; case 6: g_sink += 7; break; case 7: g_sink += 8; break;
            case 8: g_sink += 9; break; case 9: g_sink += 10; break; case 10: g_sink += 11; break; case 11: g_sink += 12; break;
            case 12: g_sink += 13; break; case 13: g_sink += 14; break; case 14: g_sink += 15; break; default: g_sink += 16; break;
        }
        for (UINT i = 0; i < d.ConstantBuffers && i < 16; i++) {
            ID3D11ShaderReflectionConstantBuffer *cb = r->lpVtbl->GetConstantBufferByIndex(r, i);
            D3D11_SHADER_BUFFER_DESC bd;
            if (cb && SUCCEEDED(cb->lpVtbl->GetDesc(cb, &bd))) {
                for (UINT k = 0; k < bd.Variables && k < 64; k++) {
                    ID3D11ShaderReflectionVariable *var = cb->lpVtbl->GetVariableByIndex(cb, k);
                    D3D11_SHADER_VARIABLE_DESC vd;
                    if (var && SUCCEEDED(var->lpVtbl->GetDesc(var, &vd)) && vd.Name) g_sink += (unsigned)strlen(vd.Name);
                }
            }
        }
        for (UINT i = 0; i < d.InputParameters && i < 32; i++) {
            D3D11_SIGNATURE_PARAMETER_DESC pd;
            if (SUCCEEDED(r->lpVtbl->GetInputParameterDesc(r, i, &pd)) && pd.SemanticName) g_sink += (unsigned)strlen(pd.SemanticName);
        }
    }
    r->lpVtbl->Release(r);
}
static void create(const char *profile, ID3DBlob *code)
{
    features(code);
    if (!g_dev) {
        D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0;
        if (FAILED(D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, 0, &want, 1, D3D11_SDK_VERSION, &g_dev, NULL, NULL))) exit(3);
    }
    const void *p = ID3D10Blob_GetBufferPointer(code); SIZE_T n = ID3D10Blob_GetBufferSize(code);
    if (profile[0] == 'v') { ID3D11VertexShader *s = NULL; if (SUCCEEDED(ID3D11Device_CreateVertexShader(g_dev, p, n, NULL, &s))) ID3D11VertexShader_Release(s); }
    else { ID3D11PixelShader *s = NULL; if (SUCCEEDED(ID3D11Device_CreatePixelShader(g_dev, p, n, NULL, &s))) ID3D11PixelShader_Release(s); }
}
static int write_file(const char *path, const uint8_t *d, size_t n)
{
    FILE *f = fopen(path, "wb"); if (!f) return 0;
    fwrite(d, 1, n, f); fclose(f); return 1;
}
static int fuzz_one(const uint8_t *data, size_t size)
{
    static char dir[512];
    if (!dir[0]) {
        snprintf(dir, sizeof dir, "%s", fuzz_temp_path("_shader")); CreateDirectoryA(dir, NULL);
        _putenv_s("RECOMP_GAME_OVERLAY", dir);
    }
    if (size >= 8 && !memcmp(data, "NV2ASED1", 8)) {
        char path[600]; snprintf(path, sizeof path, "%s/shader-seed.pack", dir);
        if (!write_file(path, data, size)) return 0;
        open_seed();
        for (uint32_t i = 0; i < seed_count && i < 4096; i++) {
            const SeedEntry *e = seed_find(seed_index[i].hash, seed_index[i].length, seed_index[i].kind);
            ID3DBlob *code = NULL;
            const char *profile = seed_index[i].kind == 1 ? "ps_5_0" : "vs_5_0";
            if (!e || FAILED(D3DCreateBlob(e->size, &code))) continue;
            memcpy(ID3D10Blob_GetBufferPointer(code), seed_view + e->offset, e->size);
            if (valid_blob(profile, &code)) { create(profile, code); ID3D10Blob_Release(code); }
        }
        if (seed_view) UnmapViewOfFile(seed_view);
        seed_view = NULL; seed_index = NULL; seed_count = 0; seed_bytes = 0;
        return 0;
    }
    if (size < 1) return 0;
    const char *profile = data[0] & 1 ? "ps_5_0" : "vs_5_0";
    char path[600]; snprintf(path, sizeof path, "%s/v2-0000000000000000-1-o3.%s", dir, data[0] & 1 ? "psc" : "vsc");
    if (!write_file(path, data + 1, size - 1)) return 0;
    WCHAR wpath[600]; MultiByteToWideChar(CP_ACP, 0, path, -1, wpath, 600);
    ID3DBlob *code = NULL;
    if (read_blob(wpath, profile, &code) && code) { create(profile, code); ID3D10Blob_Release(code); }
    return 0;
}
