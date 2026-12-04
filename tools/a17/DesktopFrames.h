// Read the A17 lab compositor's ordered layers on the same adapter as gfxstream.
#pragma once
#include <d3d11_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace openwsa::lab {
using Microsoft::WRL::ComPtr;
constexpr unsigned Width = 960, Height = 540;
struct Layer {
    uint64_t texture, fence, value;
    int32_t left, top, right, bottom;
    float sx, sy, ex, ey;
};

static_assert(sizeof(Layer) == 56, "The ctypes Layer must match the native x64 layout");

class DesktopFrames {
    struct Copy {
        ComPtr<ID3D11Texture2D> texture;
        D3D11_TEXTURE2D_DESC desc{};
    };
    // Retain staging allocations across frames, never the producer's shared handles.
    static constexpr unsigned MaxLayers = 129; // 128 device layers and one client target.
    std::array<Copy, MaxLayers> copies_{};

    static bool isRgba(DXGI_FORMAT f) {
        return f == DXGI_FORMAT_R8G8B8A8_UNORM || f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
               f == DXGI_FORMAT_R8G8B8A8_TYPELESS;
    }

    static bool queueCopy(ID3D11Device1* device, ID3D11DeviceContext* context, const Layer& layer, Copy& copy) {
        ComPtr<ID3D11Texture2D> src;
        auto handle = reinterpret_cast<HANDLE>(static_cast<uintptr_t>(layer.texture));
        if (FAILED(device->OpenSharedResource1(handle, IID_PPV_ARGS(src.GetAddressOf()))) &&
            FAILED(device->OpenSharedResource(handle, IID_PPV_ARGS(src.GetAddressOf())))) return false;
        ComPtr<IDXGIKeyedMutex> mutex;
        ComPtr<ID3D11Fence> fence;
        ComPtr<ID3D11DeviceContext4> context4;
        if (layer.fence) {
            ComPtr<ID3D11Device5> device5;
            if (FAILED(device->QueryInterface(IID_PPV_ARGS(device5.GetAddressOf()))) ||
                FAILED(context->QueryInterface(IID_PPV_ARGS(context4.GetAddressOf()))) ||
                FAILED(device5->OpenSharedFence(reinterpret_cast<HANDLE>(static_cast<uintptr_t>(layer.fence)),
                                                IID_PPV_ARGS(fence.GetAddressOf()))) ||
                FAILED(context4->Wait(fence.Get(), layer.value))) return false;
        } else if (SUCCEEDED(src.As(&mutex)) && mutex->AcquireSync(1, 4) != S_OK) {
            return false;
        }
        D3D11_TEXTURE2D_DESC desc{};
        src->GetDesc(&desc);
        bool usable = desc.Width <= 4096 && desc.Height <= 4096 && desc.ArraySize == 1 &&
                      desc.MipLevels == 1 && desc.SampleDesc.Count == 1 &&
                      (isRgba(desc.Format) || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                       desc.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB);
        if (usable && (!copy.texture || desc.Width != copy.desc.Width || desc.Height != copy.desc.Height ||
                       desc.Format != copy.desc.Format)) {
            copy.desc = desc;
            desc.Usage = D3D11_USAGE_STAGING;
            desc.BindFlags = desc.MiscFlags = 0;
            desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            usable = SUCCEEDED(device->CreateTexture2D(&desc, nullptr, copy.texture.ReleaseAndGetAddressOf()));
        }
        if (usable) context->CopyResource(copy.texture.Get(), src.Get());
        if (mutex) mutex->ReleaseSync(0);
        if (fence) context4->Signal(fence.Get(), layer.value + 1);
        return usable;
    }

    static unsigned bgra(unsigned p, bool rgba) {
        return rgba ? (p & 0xff00ff00u) | ((p & 255u) << 16) | ((p >> 16) & 255u) : p;
    }
    static unsigned over(unsigned src, unsigned dst) {
        unsigned a = src >> 24;
        if (a == 255) return src;
        if (!a) return dst;
        const auto channel = [=](unsigned shift) {
            const unsigned background = ((dst >> shift) & 255) * (255 - a);
            return std::min(255u, ((src >> shift) & 255) + (background + 127) / 255);
        };
        return 0xff000000u | (channel(16) << 16) | (channel(8) << 8) | channel(0);
    }
    static void draw(const Layer& l, const Copy& tex, const D3D11_MAPPED_SUBRESOURCE& map,
                     unsigned* dst, bool first) {
        int x0 = std::max(0, l.left), x1 = std::min(int(Width), l.right);
        int y0 = std::max(0, l.top), y1 = std::min(int(Height), l.bottom);
        if (x0 >= x1 || y0 >= y1) return;
        float sx = l.sx, sy = l.sy, ex = l.ex, ey = l.ey;
        if (!(sx >= 0 && sy >= 0 && sx < ex && sy < ey && ex <= tex.desc.Width && ey <= tex.desc.Height)) {
            sx = sy = 0; ex = float(tex.desc.Width); ey = float(tex.desc.Height);
        }
        const float dx = (ex - sx) / (float(l.right) - float(l.left));
        const float dy = (ey - sy) / (float(l.bottom) - float(l.top));
        const bool rgba = isRgba(tex.desc.Format);
        for (int y = y0; y < y1; ++y) {
            const auto yy = std::clamp(int(sy + (float(y) - float(l.top) + .5f) * dy), 0, int(tex.desc.Height)-1);
            auto* row = reinterpret_cast<const unsigned*>(static_cast<const char*>(map.pData) + size_t(yy)*map.RowPitch);
            auto* out = dst + y*Width;
            if (dx == 1.f && l.left >= -4096 && sx == std::floor(sx)) {
                auto* in = row + (x0 - l.left + int(sx));
                if (first && !rgba) std::memcpy(out+x0, in, (x1-x0)*sizeof(unsigned));
                else if (first) for (int x=x0; x<x1; ++x) out[x] = bgra(*in++, rgba);
                else for (int x=x0; x<x1; ++x) out[x] = over(bgra(*in++, rgba), out[x]);
            } else {
                for (int x=x0; x<x1; ++x) {
                    int xx = std::clamp(int(sx + (float(x)-float(l.left)+.5f)*dx), 0, int(tex.desc.Width)-1);
                    unsigned pixel = bgra(row[xx], rgba);
                    out[x] = first ? pixel : over(pixel, out[x]);
                }
            }
        }
    }

public:
    bool compose(ID3D11Device1* device, const Layer* layers, unsigned count, unsigned* out) {
        if (!device || !layers || !out || !count || count > copies_.size()) return false;
        ComPtr<ID3D11DeviceContext> context;
        device->GetImmediateContext(context.GetAddressOf());
        std::array<unsigned, MaxLayers> indices{};
        bool complete = true;
        for (unsigned i=0; i<count; ++i) {
            unsigned j=0;
            while (j<i && (layers[j].texture != layers[i].texture || layers[j].fence != layers[i].fence ||
                           layers[j].value != layers[i].value)) ++j;
            indices[i] = j;
            // Drain every producer even if an earlier layer was unavailable.
            if (j == i && !queueCopy(device, context.Get(), layers[i], copies_[i])) complete = false;
        }
        if (!complete) return false;
        std::fill_n(out, Width*Height, 0xff000000u);
        for (unsigned i=0; i<count; ++i) {
            auto& copy = copies_[indices[i]];
            D3D11_MAPPED_SUBRESOURCE map{};
            if (FAILED(context->Map(copy.texture.Get(), 0, D3D11_MAP_READ, 0, &map))) return false;
            draw(layers[i], copy, map, out, i==0);
            context->Unmap(copy.texture.Get(), 0);
        }
        return true;
    }
};

} // namespace openwsa::lab
