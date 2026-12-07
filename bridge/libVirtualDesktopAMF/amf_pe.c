#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include "unixlib.h"
#include "unix_abi.h"

typedef struct Size2 {
    int32_t Width;
    int32_t Height;
} Size2;

typedef struct AmfContext {
    ID3D11Device *device;
    ID3D11DeviceContext *d3d_ctx;
} AmfContext;

typedef struct AmfEncoder {
    AmfContext *ctx;
    uint64_t unix_handle;
    ID3D11Texture2D **inputs;
    ID3D11Texture2D **stagings;
    int32_t input_count;
    int32_t width;
    int32_t height;
    int32_t want_readback;
    CRITICAL_SECTION lock;
} AmfEncoder;

static BOOL g_unix_ready = FALSE;

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, void *reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        if (!__wine_init_unix_call()) {
            g_unix_ready = TRUE;
        }
    }
    return TRUE;
}

static void release_buffers_locked(AmfEncoder *enc)
{
    if (enc->inputs) {
        for (int i = 0; i < enc->input_count; i++) {
            if (enc->inputs[i]) {
                ID3D11Texture2D_Release(enc->inputs[i]);
            }
        }
        free(enc->inputs);
        enc->inputs = NULL;
    }
    if (enc->stagings) {
        for (int i = 0; i < enc->input_count; i++) {
            if (enc->stagings[i]) {
                ID3D11Texture2D_Release(enc->stagings[i]);
            }
        }
        free(enc->stagings);
        enc->stagings = NULL;
    }
    enc->input_count = 0;
}

uint8_t __cdecl AMFInitialize(void)
{
    if (!g_unix_ready) return 0;
    struct vd_amf_init_params p = { 0 };
    WINE_UNIX_CALL(VD_AMF_UNIX_INIT, &p);
    return p.ok ? 1 : 0;
}

void __cdecl AMFShutdown(void)
{
}

void * __cdecl AMFCreateContext(void *d3d11_device)
{
    if (!d3d11_device) return NULL;
    AmfContext *ctx = (AmfContext *)calloc(1, sizeof(AmfContext));
    if (!ctx) return NULL;
    ctx->device = (ID3D11Device *)d3d11_device;
    ID3D11Device_AddRef(ctx->device);
    ID3D11Device_GetImmediateContext(ctx->device, &ctx->d3d_ctx);
    return ctx;
}

void __cdecl AMFReleaseContext(void *context)
{
    AmfContext *ctx = (AmfContext *)context;
    if (!ctx) return;
    if (ctx->d3d_ctx) ID3D11DeviceContext_Release(ctx->d3d_ctx);
    if (ctx->device) ID3D11Device_Release(ctx->device);
    free(ctx);
}

void * __cdecl AMFCreateEncoder(void *context, uint8_t flag)
{
    (void)flag;
    if (!g_unix_ready || !context) return NULL;
    struct vd_amf_create_encoder_params p = { 0 };
    WINE_UNIX_CALL(VD_AMF_UNIX_CREATE_ENCODER, &p);
    if (!p.handle) return NULL;

    AmfEncoder *enc = (AmfEncoder *)calloc(1, sizeof(AmfEncoder));
    if (!enc) {
        struct vd_amf_release_encoder_params rp = { p.handle };
        WINE_UNIX_CALL(VD_AMF_UNIX_RELEASE_ENCODER, &rp);
        return NULL;
    }
    enc->ctx = (AmfContext *)context;
    enc->unix_handle = p.handle;
    InitializeCriticalSection(&enc->lock);
    return enc;
}

void __cdecl AMFReleaseEncoder(void *encoder)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc) return;
    EnterCriticalSection(&enc->lock);
    release_buffers_locked(enc);
    if (enc->unix_handle) {
        struct vd_amf_release_encoder_params rp = { enc->unix_handle };
        WINE_UNIX_CALL(VD_AMF_UNIX_RELEASE_ENCODER, &rp);
        enc->unix_handle = 0;
    }
    LeaveCriticalSection(&enc->lock);
    DeleteCriticalSection(&enc->lock);
    free(enc);
}

uint8_t __cdecl AMFApplyCodec(void *encoder, int32_t codec, Size2 in_size, Size2 out_size,
                              uint8_t b1, uint8_t b2, uint8_t b3)
{
    (void)in_size; (void)b1; (void)b2; (void)b3;
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->unix_handle) return 0;

    struct vd_amf_apply_codec_params p = {
        .handle = enc->unix_handle,
        .codec = codec,
        .width = out_size.Width,
        .height = out_size.Height,
        .ok = 0,
        .want_readback = 0
    };
    EnterCriticalSection(&enc->lock);
    WINE_UNIX_CALL(VD_AMF_UNIX_APPLY_CODEC, &p);
    if (p.ok) {
        enc->width = out_size.Width;
        enc->height = out_size.Height;
        enc->want_readback = p.want_readback;
    }
    LeaveCriticalSection(&enc->lock);
    return p.ok ? 1 : 0;
}

void __cdecl AMFSetBitrate(void *encoder, int64_t bitrate)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->unix_handle) return;
    struct vd_amf_set_bitrate_params p = { enc->unix_handle, bitrate };
    WINE_UNIX_CALL(VD_AMF_UNIX_SET_BITRATE, &p);
}

void __cdecl AMFSetFramerate(void *encoder, int32_t framerate)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->unix_handle) return;
    struct vd_amf_set_framerate_params p = { enc->unix_handle, framerate };
    WINE_UNIX_CALL(VD_AMF_UNIX_SET_FRAMERATE, &p);
}

uint8_t __cdecl AMFCreateInputBuffers(void *encoder, Size2 size, int32_t count)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->ctx || count <= 0) return 0;

    EnterCriticalSection(&enc->lock);
    release_buffers_locked(enc);

    enc->inputs = (ID3D11Texture2D **)calloc((size_t)count, sizeof(ID3D11Texture2D *));
    if (!enc->inputs) {
        LeaveCriticalSection(&enc->lock);
        return 0;
    }

    D3D11_TEXTURE2D_DESC desc = { 0 };
    desc.Width = (UINT)size.Width;
    desc.Height = (UINT)size.Height;
    desc.MipLevels = 1;
    desc.ArraySize = 1;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;

    for (int i = 0; i < count; i++) {
        HRESULT hr = ID3D11Device_CreateTexture2D(enc->ctx->device, &desc, NULL, &enc->inputs[i]);
        if (FAILED(hr)) {
            enc->input_count = i;
            release_buffers_locked(enc);
            LeaveCriticalSection(&enc->lock);
            return 0;
        }
    }

    enc->stagings = (ID3D11Texture2D **)calloc((size_t)count, sizeof(ID3D11Texture2D *));
    if (!enc->stagings) {
        enc->input_count = count;
        release_buffers_locked(enc);
        LeaveCriticalSection(&enc->lock);
        return 0;
    }

    D3D11_TEXTURE2D_DESC sdesc = desc;
    sdesc.Usage = D3D11_USAGE_STAGING;
    sdesc.BindFlags = 0;
    sdesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (int i = 0; i < count; i++) {
        HRESULT hr = ID3D11Device_CreateTexture2D(enc->ctx->device, &sdesc, NULL, &enc->stagings[i]);
        if (FAILED(hr)) {
            enc->input_count = count;
            release_buffers_locked(enc);
            LeaveCriticalSection(&enc->lock);
            return 0;
        }
    }

    enc->input_count = count;
    enc->width = size.Width;
    enc->height = size.Height;
    LeaveCriticalSection(&enc->lock);
    return 1;
}

void __cdecl AMFReleaseInputBuffers(void *encoder)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc) return;
    EnterCriticalSection(&enc->lock);
    release_buffers_locked(enc);
    LeaveCriticalSection(&enc->lock);
}

void * __cdecl AMFGetInputBuffer(void *encoder, int32_t index)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc) return NULL;
    EnterCriticalSection(&enc->lock);
    ID3D11Texture2D *tex = NULL;
    if (enc->inputs && index >= 0 && index < enc->input_count && enc->inputs[index]) {
        tex = enc->inputs[index];
        /* SharpDX Texture2D(IntPtr) takes ownership of one COM reference. */
        ID3D11Texture2D_AddRef(tex);
    }
    LeaveCriticalSection(&enc->lock);
    return tex;
}

uint8_t __cdecl AMFSubmitInput(void *encoder, int32_t index, uint8_t force_keyframe)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->ctx || !enc->unix_handle) return 0;

    EnterCriticalSection(&enc->lock);
    if (!enc->inputs || !enc->stagings || index < 0 || index >= enc->input_count || !enc->inputs[index] || !enc->stagings[index]) {
        LeaveCriticalSection(&enc->lock);
        return 0;
    }

    char env_buf[8];
    BOOL skip_readback = (GetEnvironmentVariableA("VDLINUX_TEST_PATTERN", env_buf, sizeof(env_buf)) > 0) ||
                         (!enc->want_readback && GetEnvironmentVariableA("VDLINUX_LINUX_CAPTURE", env_buf, sizeof(env_buf)) > 0);

    struct vd_amf_submit_frame_params p = {
        .handle = enc->unix_handle,
        .bgra_ptr = 0,
        .row_pitch = 0,
        .width = enc->width,
        .height = enc->height,
        .buffer_index = index,
        .force_keyframe = force_keyframe ? 1 : 0,
        .ok = 0
    };

    if (skip_readback) {
        WINE_UNIX_CALL(VD_AMF_UNIX_SUBMIT_FRAME, &p);
        LeaveCriticalSection(&enc->lock);
        return p.ok ? 1 : 0;
    }

    ID3D11Texture2D *stg = enc->stagings[index];
    ID3D11DeviceContext_CopyResource(enc->ctx->d3d_ctx, (ID3D11Resource *)stg, (ID3D11Resource *)enc->inputs[index]);
    D3D11_MAPPED_SUBRESOURCE mapped = { 0 };
    HRESULT hr = ID3D11DeviceContext_Map(enc->ctx->d3d_ctx, (ID3D11Resource *)stg, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr)) {
        LeaveCriticalSection(&enc->lock);
        return 0;
    }

    p.bgra_ptr = (uint64_t)(uintptr_t)mapped.pData;
    p.row_pitch = (int32_t)mapped.RowPitch;
    WINE_UNIX_CALL(VD_AMF_UNIX_SUBMIT_FRAME, &p);
    ID3D11DeviceContext_Unmap(enc->ctx->d3d_ctx, (ID3D11Resource *)stg, 0);
    LeaveCriticalSection(&enc->lock);
    return p.ok ? 1 : 0;
}

void __cdecl AMFFlushEncoder(void *encoder)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->unix_handle) return;
    struct vd_amf_flush_params p = { enc->unix_handle };
    WINE_UNIX_CALL(VD_AMF_UNIX_FLUSH, &p);
}

uint8_t __cdecl AMFTryAcquireOutputBuffer(void *encoder, void **out_data, int32_t *out_size, int32_t *out_index)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->unix_handle || !out_data || !out_size || !out_index) return 0;

    struct vd_amf_acquire_output_params p = { .handle = enc->unix_handle };
    WINE_UNIX_CALL(VD_AMF_UNIX_ACQUIRE_OUTPUT, &p);
    if (!p.ok) {
        *out_data = NULL;
        *out_size = 0;
        *out_index = -1;
        return 0;
    }
    *out_data = (void *)(uintptr_t)p.out_ptr;
    *out_size = p.out_size;
    *out_index = p.out_index;
    return 1;
}

void __cdecl AMFReleaseOutputBuffer(void *encoder)
{
    AmfEncoder *enc = (AmfEncoder *)encoder;
    if (!enc || !enc->unix_handle) return;
    struct vd_amf_release_output_params p = { enc->unix_handle };
    WINE_UNIX_CALL(VD_AMF_UNIX_RELEASE_OUTPUT, &p);
}
