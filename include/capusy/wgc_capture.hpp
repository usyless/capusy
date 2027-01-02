#pragma once

#include "capture_logic.hpp"
#include "common.hpp"
#include "recording_logic.hpp"
#include "ui/preview_math.hpp"
#include "ui/thumbs.hpp"

#include <usylibpp/ui/wgc.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace capusy {

struct WgcMonitorRect {
    HMONITOR hmon = nullptr;
    RECT rect{}; // physical virtual-screen pixels
};

struct WgcGpuMonitorFrame {
    HMONITOR hmon = nullptr;
    RECT rect{};
    wil::com_ptr<ID3D11Texture2D> texture; // GPU-only B8G8R8A8_UNORM on shared D3D11 device
};

namespace wgc_detail = usylibpp::ui::wgc;

/// Per-device cache of D3D11 CPU-read staging textures plus WinRT WGC device & activation factories.
/// Avoids recreating staging textures, WinRT IDirect3DDevice wrappers, and activation factories per capture,
/// and prevents mid-capture reallocation on mixed-resolution multi-monitor setups.
/// Clear via `reset()` on device loss / idle trim / shutdown.
class WgcStagingCache {
public:
    struct WgcCaptureContext {
        ID3D11Device* d3d = nullptr;
        ID3D11DeviceContext* ctx = nullptr;
        ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice* winrt_dev = nullptr;
        IGraphicsCaptureItemInterop* item_interop = nullptr;
        ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2* pool_statics = nullptr;

        [[nodiscard]] bool valid() const noexcept {
            return d3d != nullptr && ctx != nullptr && winrt_dev != nullptr &&
                   item_interop != nullptr && pool_statics != nullptr;
        }
    };

    WgcStagingCache() = default;
    WgcStagingCache(const WgcStagingCache&) = delete;
    WgcStagingCache& operator=(const WgcStagingCache&) = delete;
    WgcStagingCache(WgcStagingCache&&) = delete;
    WgcStagingCache& operator=(WgcStagingCache&&) = delete;
    ~WgcStagingCache() { reset(); }

    void reset() noexcept {
        entries_.clear();
        wgc_detail::close_winrt_object(winrt_dev_.get());
        winrt_dev_.reset();
        item_interop_.reset();
        pool_statics_.reset();
        if (ctx_) {
            ctx_->Flush();
            ctx_.reset();
        }
        device_ = nullptr;
        ro_.reset();
    }

    /// Acquires (and caches) the WinRT `IDirect3DDevice` wrapper and WGC activation factories for `dev`.
    [[nodiscard]] WgcCaptureContext acquire_wgc_context(ID3D11Device* dev) noexcept {
        if (!dev) return {};
        validate_device(dev);
        if (!ro_) {
            ro_.emplace(RO_INIT_SINGLETHREADED);
            if (!ro_->ok()) {
                ro_.reset();
                return {};
            }
        }
        if (!ctx_) {
            dev->GetImmediateContext(&ctx_);
            if (!ctx_) return {};
            wil::com_ptr<ID3D10Multithread> mt;
            if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&mt))) && mt) {
                mt->SetMultithreadProtected(TRUE);
            }
        }
        if (!winrt_dev_) {
            wil::com_ptr<IDXGIDevice> dxgi_dev;
            if (FAILED(dev->QueryInterface(IID_PPV_ARGS(&dxgi_dev))) || !dxgi_dev) return {};
            wil::com_ptr<IInspectable> insp;
            if (FAILED(CreateDirect3D11DeviceFromDXGIDevice(dxgi_dev.get(), &insp)) || !insp) return {};
            winrt_dev_ = insp.try_query<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice>();
            if (!winrt_dev_) return {};
        }
        if (!item_interop_) {
            if (FAILED(wgc_detail::get_activation_factory(
                    RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem, item_interop_)) || !item_interop_) {
                return {};
            }
        }
        if (!pool_statics_) {
            if (FAILED(wgc_detail::get_activation_factory(
                    RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool, pool_statics_)) || !pool_statics_) {
                return {};
            }
        }
        return WgcCaptureContext{
            .d3d = dev,
            .ctx = ctx_.get(),
            .winrt_dev = winrt_dev_.get(),
            .item_interop = item_interop_.get(),
            .pool_statics = pool_statics_.get(),
        };
    }

    static constexpr size_t MAX_CACHED_ENTRIES = 4u;

    /// Acquires a single staging texture of at least `min_w x min_h` on `dev` without monotonically
    /// inflating cached textures into cross-dimension unions.
    [[nodiscard]] ID3D11Texture2D* acquire_single(ID3D11Device* dev, UINT min_w, UINT min_h) noexcept {
        if (!dev || min_w == 0u || min_h == 0u) return nullptr;
        validate_device(dev);
        const Entry* best = nullptr;
        uint64_t best_area = std::numeric_limits<uint64_t>::max();
        for (const Entry& e : entries_) {
            if (e.tex && e.w >= min_w && e.h >= min_h) {
                const uint64_t area = static_cast<uint64_t>(e.w) * e.h;
                if (area < best_area) {
                    best_area = area;
                    best = &e;
                }
            }
        }
        if (best) return best->tex.get();

        // Grow an entry that is strictly dominated by (min_w, min_h), avoiding dead-space unions.
        Entry* dominated = nullptr;
        uint64_t dom_area = 0;
        for (Entry& e : entries_) {
            if (e.w <= min_w && e.h <= min_h) {
                const uint64_t area = static_cast<uint64_t>(e.w) * e.h;
                if (!dominated || area > dom_area) {
                    dom_area = area;
                    dominated = &e;
                }
            }
        }
        if (dominated) {
            return recreate_entry(dev, *dominated, min_w, min_h);
        }

        if (entries_.size() < MAX_CACHED_ENTRIES) {
            try {
                entries_.emplace_back();
            } catch (...) {
                return nullptr;
            }
            return recreate_entry(dev, entries_.back(), min_w, min_h);
        }

        const auto smallest = std::ranges::min_element(entries_, [](const Entry& a, const Entry& b) noexcept {
            return (static_cast<uint64_t>(a.w) * a.h) < (static_cast<uint64_t>(b.w) * b.h);
        });
        return recreate_entry(dev, *smallest, min_w, min_h);
    }

    /// Acquires `sizes.size()` distinct staging textures upfront (one per monitor slot) so all
    /// ready monitor GPU copies can be issued before blocking on `Map()`.
    bool acquire_many(ID3D11Device* dev, std::span<const std::pair<UINT, UINT>> sizes,
                      std::vector<ID3D11Texture2D*>& out) noexcept {
        out.clear();
        if (!dev || sizes.empty()) return false;
        validate_device(dev);
        try {
            out.assign(sizes.size(), nullptr);
            std::vector<bool> used(entries_.size(), false);

            // Pass 1: assign smallest fitting cached texture to each slot.
            for (size_t si = 0; si < sizes.size(); ++si) {
                const auto [rw, rh] = sizes[si];
                if (rw == 0u || rh == 0u) continue;
                size_t best_ei = entries_.size();
                uint64_t best_area = std::numeric_limits<uint64_t>::max();
                for (size_t ei = 0; ei < entries_.size(); ++ei) {
                    if (used[ei] || !entries_[ei].tex) continue;
                    if (entries_[ei].w >= rw && entries_[ei].h >= rh) {
                        const uint64_t area = static_cast<uint64_t>(entries_[ei].w) * entries_[ei].h;
                        if (area < best_area) {
                            best_area = area;
                            best_ei = ei;
                        }
                    }
                }
                if (best_ei < entries_.size()) {
                    used[best_ei] = true;
                    out[si] = entries_[best_ei].tex.get();
                }
            }

            // Pass 2: grow a dominated unused entry, allocate a new entry up to cap, or replace smallest unused entry.
            const size_t entry_cap = std::max(sizes.size(), MAX_CACHED_ENTRIES);
            for (size_t si = 0; si < sizes.size(); ++si) {
                const auto [rw, rh] = sizes[si];
                if (rw == 0u || rh == 0u || out[si] != nullptr) continue;

                size_t dom_ei = entries_.size();
                uint64_t dom_area = 0;
                for (size_t ei = 0; ei < entries_.size(); ++ei) {
                    if (used[ei]) continue;
                    if (entries_[ei].w <= rw && entries_[ei].h <= rh) {
                        const uint64_t area = static_cast<uint64_t>(entries_[ei].w) * entries_[ei].h;
                        if (dom_ei == entries_.size() || area > dom_area) {
                            dom_area = area;
                            dom_ei = ei;
                        }
                    }
                }
                if (dom_ei < entries_.size()) {
                    used[dom_ei] = true;
                    out[si] = recreate_entry(dev, entries_[dom_ei], rw, rh);
                } else if (entries_.size() < entry_cap) {
                    entries_.emplace_back();
                    used.push_back(true);
                    out[si] = recreate_entry(dev, entries_.back(), rw, rh);
                } else {
                    size_t reuse_ei = entries_.size();
                    uint64_t min_area = std::numeric_limits<uint64_t>::max();
                    for (size_t ei = 0; ei < entries_.size(); ++ei) {
                        if (used[ei]) continue;
                        const uint64_t area = static_cast<uint64_t>(entries_[ei].w) * entries_[ei].h;
                        if (area < min_area) {
                            min_area = area;
                            reuse_ei = ei;
                        }
                    }
                    if (reuse_ei < entries_.size()) {
                        used[reuse_ei] = true;
                        out[si] = recreate_entry(dev, entries_[reuse_ei], rw, rh);
                    } else {
                        entries_.emplace_back();
                        used.push_back(true);
                        out[si] = recreate_entry(dev, entries_.back(), rw, rh);
                    }
                }
                if (!out[si]) return false;
            }
            return true;
        } catch (...) {
            out.clear();
            return false;
        }
    }

private:
    struct Entry {
        wil::com_ptr<ID3D11Texture2D> tex;
        UINT w = 0;
        UINT h = 0;
    };

    void validate_device(ID3D11Device* dev) noexcept {
        if (device_ == dev) {
            if (!entries_.empty() && entries_.front().tex) {
                wil::com_ptr<ID3D11Device> owner;
                entries_.front().tex->GetDevice(&owner);
                if (owner.get() == dev) return;
            } else if (ctx_) {
                wil::com_ptr<ID3D11Device> owner;
                ctx_->GetDevice(&owner);
                if (owner.get() == dev) return;
            } else {
                return;
            }
        }
        reset();
        device_ = dev;
    }

    static ID3D11Texture2D* recreate_entry(ID3D11Device* dev, Entry& e, UINT w, UINT h) noexcept {
        e.tex.reset();
        e.w = 0;
        e.h = 0;
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = w;
        sd.Height = h;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev->CreateTexture2D(&sd, nullptr, &e.tex)) || !e.tex) return nullptr;
        e.w = w;
        e.h = h;
        return e.tex.get();
    }

    std::optional<wgc_detail::RoScope> ro_;
    ID3D11Device* device_ = nullptr;
    wil::com_ptr<ID3D11DeviceContext> ctx_;
    wil::com_ptr<ABI::Windows::Graphics::DirectX::Direct3D11::IDirect3DDevice> winrt_dev_;
    wil::com_ptr<IGraphicsCaptureItemInterop> item_interop_;
    wil::com_ptr<ABI::Windows::Graphics::Capture::IDirect3D11CaptureFramePoolStatics2> pool_statics_;
    std::vector<Entry> entries_;
};

/// Captures all monitors in `monitors` directly into GPU-only `ID3D11Texture2D` surfaces on `shared_d3d`
/// without any CPU staging readback or dead-space allocation (used by `RegionOverlay` for zero-copy freezeframes).
inline std::optional<std::vector<WgcGpuMonitorFrame>> wgc_capture_monitors_to_gpu(
    std::span<const WgcMonitorRect> monitors, bool include_cursor, ID3D11Device* shared_d3d,
    WgcStagingCache* staging_cache = nullptr) {
    if (!shared_d3d || monitors.empty()) return std::nullopt;

    WgcStagingCache local_cache;
    WgcStagingCache& cache = staging_cache ? *staging_cache : local_cache;
    const WgcStagingCache::WgcCaptureContext wgc_ctx = cache.acquire_wgc_context(shared_d3d);
    if (!wgc_ctx.valid()) return std::nullopt;

    struct Slot {
        WgcMonitorRect mon{};
        UINT mw = 0;
        UINT mh = 0;
        wgc_detail::MonitorCaptureSession session;
        wil::com_ptr<ID3D11Texture2D> dst_tex;
        bool done = false;
    };

    const auto clear_tex_black = [&](ID3D11Texture2D* tex) noexcept {
        if (!tex) return;
        wil::com_ptr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(wgc_ctx.d3d->CreateRenderTargetView(tex, nullptr, &rtv)) && rtv) {
            constexpr std::array<float, 4> black = {0.0f, 0.0f, 0.0f, 1.0f};
            wgc_ctx.ctx->ClearRenderTargetView(rtv.get(), black.data());
        }
    };

    std::vector<std::unique_ptr<Slot>> slots;
    slots.reserve(monitors.size());

    for (const WgcMonitorRect& m : monitors) {
        const int mw = m.rect.right - m.rect.left;
        const int mh = m.rect.bottom - m.rect.top;
        if (!m.hmon || mw <= 0 || mh <= 0) continue;

        auto s = std::make_unique<Slot>();
        s->mon = m;
        s->mw = static_cast<UINT>(mw);
        s->mh = static_cast<UINT>(mh);

        D3D11_TEXTURE2D_DESC td{};
        td.Width = s->mw;
        td.Height = s->mh;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = static_cast<UINT>(D3D11_BIND_SHADER_RESOURCE) | static_cast<UINT>(D3D11_BIND_RENDER_TARGET);
        if (FAILED(wgc_ctx.d3d->CreateTexture2D(&td, nullptr, &s->dst_tex)) || !s->dst_tex) {
            continue;
        }
        if (s->session.start(wgc_ctx.winrt_dev, m.hmon, include_cursor, 1, 0,
                             ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                             false, wgc_ctx.item_interop, wgc_ctx.pool_statics)) {
            slots.push_back(std::move(s));
        }
    }
    if (slots.empty()) return std::nullopt;

    const ULONGLONG deadline = GetTickCount64() + 1000u;
    size_t completed = 0;
    std::vector<HANDLE> wait_handles;
    wait_handles.reserve(slots.size());

    while (completed < slots.size()) {
        for (auto& s : slots) {
            if (s->done) continue;
            const bool got = s->session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                const UINT avail_w = (content_sz.Width > 0) ? std::min<UINT>(td.Width, static_cast<UINT>(content_sz.Width)) : td.Width;
                const UINT avail_h = (content_sz.Height > 0) ? std::min<UINT>(td.Height, static_cast<UINT>(content_sz.Height)) : td.Height;
                const UINT cw = std::min<UINT>(avail_w, s->mw);
                const UINT ch = std::min<UINT>(avail_h, s->mh);
                if (cw < s->mw || ch < s->mh) {
                    clear_tex_black(s->dst_tex.get());
                }
                if (cw > 0u && ch > 0u) {
                    const D3D11_BOX box{.left = 0, .top = 0, .front = 0, .right = cw, .bottom = ch, .back = 1};
                    wgc_ctx.ctx->CopySubresourceRegion(s->dst_tex.get(), 0, 0, 0, 0, tex, 0, &box);
                }
            });
            if (got) {
                s->done = true;
                s->session.stop();
                ++completed;
            }
        }
        if (completed >= slots.size()) break;

        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;

        wait_handles.clear();
        for (const auto& s : slots) {
            if (!s->done) {
                if (HANDLE h = s->session.event_handle()) wait_handles.push_back(h);
            }
        }
        if (wait_handles.empty()) break;

        const DWORD wait_ms = static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 100u));
        const DWORD count = static_cast<DWORD>(std::min<size_t>(wait_handles.size(), MAXIMUM_WAIT_OBJECTS));
        (void)WaitForMultipleObjects(count, wait_handles.data(), FALSE, wait_ms);
    }

    std::vector<WgcGpuMonitorFrame> out;
    if (completed > 0u) {
        out.reserve(slots.size());
        for (const auto& s : slots) {
            if (!s->done) {
                clear_tex_black(s->dst_tex.get());
            }
            s->session.stop();
            out.push_back(WgcGpuMonitorFrame{
                .hmon = s->mon.hmon,
                .rect = s->mon.rect,
                .texture = std::move(s->dst_tex),
            });
        }
    } else {
        for (const auto& s : slots) s->session.stop();
    }
    slots.clear();
    if (out.empty()) return std::nullopt;
    return out;
}

/// Captures all monitors in `monitors` in parallel using Windows.Graphics.Capture (borderless on Windows 11,
/// native DWM cursor & HDR-to-SDR tone mapping) and writes them into an opaque 32bpp BGRA raster spanning `bounds`.
/// Non-monitor dead space is guaranteed solid opaque black (0, 0, 0, 255), with every pixel written once.
inline std::optional<ui::Raster> wgc_capture_monitors_to_raster(
    std::span<const WgcMonitorRect> monitors, RECT bounds, bool include_cursor,
    ID3D11Device* shared_d3d = nullptr,
    WgcStagingCache* staging_cache = nullptr,
    ui::ByteBufferPool* buffer_pool = nullptr) {
    const int vw = bounds.right - bounds.left;
    const int vh = bounds.bottom - bounds.top;
    if (vw <= 0 || vh <= 0 || monitors.empty()) return std::nullopt;

    WgcStagingCache local_staging_cache;
    std::optional<wgc_detail::RoScope> owned_ro;
    std::optional<wgc_detail::WgcDevice> owned_dev;
    WgcStagingCache::WgcCaptureContext wgc_ctx{};
    WgcStagingCache& cache = (staging_cache && shared_d3d) ? *staging_cache : local_staging_cache;
    if (shared_d3d) {
        wgc_ctx = cache.acquire_wgc_context(shared_d3d);
        if (!wgc_ctx.valid()) return std::nullopt;
    } else {
        owned_ro.emplace(RO_INIT_SINGLETHREADED);
        if (!owned_ro->ok()) return std::nullopt;
        owned_dev.emplace();
        if (!owned_dev->init(nullptr, false)) return std::nullopt;
        wgc_ctx.d3d = owned_dev->d3d.get();
        wgc_ctx.ctx = owned_dev->ctx.get();
        wgc_ctx.winrt_dev = owned_dev->winrt_dev.get();
    }

    struct Slot {
        WgcMonitorRect mon{};
        wgc_detail::MonitorCaptureSession session;
        ID3D11Texture2D* staging = nullptr;
        int dst_x = 0;
        int dst_y = 0;
        UINT req_w = 0;
        UINT req_h = 0;
        UINT cw = 0;
        UINT ch = 0;
        bool copied = false;
        bool done = false;
    };
    std::vector<std::unique_ptr<Slot>> slots;
    slots.reserve(monitors.size());

    std::vector<std::pair<UINT, UINT>> staging_sizes;
    staging_sizes.reserve(monitors.size());

    for (const WgcMonitorRect& m : monitors) {
        if (!m.hmon || m.rect.right <= m.rect.left || m.rect.bottom <= m.rect.top) continue;
        const int dst_x = m.rect.left - bounds.left;
        const int dst_y = m.rect.top - bounds.top;
        if (dst_x < 0 || dst_y < 0 || dst_x >= vw || dst_y >= vh) continue;
        const UINT req_w = std::min<UINT>(static_cast<UINT>(m.rect.right - m.rect.left), static_cast<UINT>(vw - dst_x));
        const UINT req_h = std::min<UINT>(static_cast<UINT>(m.rect.bottom - m.rect.top), static_cast<UINT>(vh - dst_y));
        if (req_w == 0u || req_h == 0u) continue;

        auto s = std::make_unique<Slot>();
        s->mon = m;
        s->dst_x = dst_x;
        s->dst_y = dst_y;
        s->req_w = req_w;
        s->req_h = req_h;
        if (s->session.start(wgc_ctx.winrt_dev, m.hmon, include_cursor, 1, 0,
                             ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                             false, wgc_ctx.item_interop, wgc_ctx.pool_statics)) {
            staging_sizes.emplace_back(req_w, req_h);
            slots.push_back(std::move(s));
        }
    }
    if (slots.empty()) return std::nullopt;

    // Acquire per-slot staging textures upfront so mixed-resolution monitors never reallocate mid-capture
    // and ready GPU copies can be batched before blocking on `Map()`.
    std::vector<ID3D11Texture2D*> slot_stagings;
    if (!cache.acquire_many(wgc_ctx.d3d, staging_sizes, slot_stagings) || slot_stagings.size() != slots.size()) {
        for (const auto& s : slots) s->session.stop();
        return std::nullopt;
    }
    for (size_t i = 0; i < slots.size(); ++i) {
        slots[i]->staging = slot_stagings[i];
    }

    ui::Raster out;
    out.w = static_cast<UINT>(vw);
    out.h = static_cast<UINT>(vh);
    const size_t pixel_count = static_cast<size_t>(vw) * static_cast<size_t>(vh);
    const size_t total_bytes = pixel_count * 4u;
    out.pixels = buffer_pool ? buffer_pool->acquire(total_bytes) : ui::ByteBuffer(total_bytes);

    std::vector<CaptureRect> covered_rects;
    covered_rects.reserve(slots.size());

    const ULONGLONG deadline = GetTickCount64() + 1000u;
    size_t completed = 0;
    std::vector<HANDLE> wait_handles;
    wait_handles.reserve(slots.size());

    while (completed < slots.size()) {
        // Phase 1: Issue GPU CopySubresourceRegion for ALL ready monitors before blocking on any Map().
        size_t batch_copied = 0;
        for (auto& s : slots) {
            if (s->done || s->copied) continue;
            const bool got = s->session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                const UINT avail_w = (content_sz.Width > 0) ? std::min<UINT>(td.Width, static_cast<UINT>(content_sz.Width)) : td.Width;
                const UINT avail_h = (content_sz.Height > 0) ? std::min<UINT>(td.Height, static_cast<UINT>(content_sz.Height)) : td.Height;
                const UINT cw = std::min<UINT>(avail_w, s->req_w);
                const UINT ch = std::min<UINT>(avail_h, s->req_h);
                if (cw == 0u || ch == 0u || !s->staging) return;

                const D3D11_BOX box{.left = 0, .top = 0, .front = 0, .right = cw, .bottom = ch, .back = 1};
                wgc_ctx.ctx->CopySubresourceRegion(s->staging, 0, 0, 0, 0, tex, 0, &box);
                s->cw = cw;
                s->ch = ch;
                s->copied = true;
                ++batch_copied;
            });
            if (got) {
                s->session.stop();
                if (!s->copied) {
                    s->done = true;
                    ++completed;
                }
            }
        }

        // Phase 2: Flush queued GPU copies so DMA runs in parallel, then Map & copy each ready monitor.
        if (batch_copied > 0u) {
            wgc_ctx.ctx->Flush();
            const size_t dst_stride = static_cast<size_t>(vw) * 4u;
            for (const auto& s : slots) {
                if (!s->copied || s->done) continue;
                D3D11_MAPPED_SUBRESOURCE mapped{};
                if (SUCCEEDED(wgc_ctx.ctx->Map(s->staging, 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                    const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
                    for (UINT y = 0; y < s->ch; ++y) {
                        const uint8_t* srow = src_base + (static_cast<size_t>(y) * mapped.RowPitch);
                        uint8_t* drow = out.pixels.data() +
                                        (static_cast<size_t>(s->dst_y + static_cast<int>(y)) * dst_stride) +
                                        (static_cast<size_t>(s->dst_x) * 4u);
                        copy_bgra_opaque_row(srow, drow, s->cw);
                    }
                    wgc_ctx.ctx->Unmap(s->staging, 0);
                    covered_rects.push_back(CaptureRect{
                        .left = s->dst_x,
                        .top = s->dst_y,
                        .right = s->dst_x + static_cast<int>(s->cw),
                        .bottom = s->dst_y + static_cast<int>(s->ch),
                    });
                }
                s->done = true;
                ++completed;
            }
        }
        if (completed >= slots.size()) break;

        const ULONGLONG now = GetTickCount64();
        if (now >= deadline) break;

        wait_handles.clear();
        for (const auto& s : slots) {
            if (!s->done) {
                if (HANDLE h = s->session.event_handle()) wait_handles.push_back(h);
            }
        }
        if (wait_handles.empty()) break;

        const DWORD wait_ms = static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 100u));
        const DWORD count = static_cast<DWORD>(std::min<size_t>(wait_handles.size(), MAXIMUM_WAIT_OBJECTS));
        (void)WaitForMultipleObjects(count, wait_handles.data(), FALSE, wait_ms);
    }

    for (const auto& s : slots) s->session.stop();
    slots.clear();
    local_staging_cache.reset();
    if (owned_dev) owned_dev->reset();

    if (covered_rects.empty()) return std::nullopt;
    // Fill only actual uncovered dead-space (or timed-out/undersized monitor) rectangles — never the active pixels.
    fill_dead_space_opaque_black(out.pixels.data(), vw, vh, covered_rects);
    return out;
}

/// Continuous multi-monitor Windows.Graphics.Capture + D3D11 GPU crop/scale/color-conversion surface
/// for zero-copy hardware Media Foundation recording (BGRA -> NV12) and fast staging readback (SW/WMV/GIF).
class WgcRegionSurface {
public:
    WgcRegionSurface() = default;
    WgcRegionSurface(const WgcRegionSurface&) = delete;
    WgcRegionSurface& operator=(const WgcRegionSurface&) = delete;
    WgcRegionSurface(WgcRegionSurface&&) = delete;
    WgcRegionSurface& operator=(WgcRegionSurface&&) = delete;
    ~WgcRegionSurface() { shutdown(); }

    struct Nv12FrameRef {
        ID3D11Texture2D* tex = nullptr;
        size_t slot_idx = 0;
        bool reused_static = false;
    };

    bool init(RECT region, std::span<const WgcMonitorRect> all_monitors,
              uint32_t src_w, uint32_t src_h, uint32_t out_w, uint32_t out_h,
              bool include_cursor, uint32_t target_fps, std::string& err,
              bool report_dirty_regions = false) {
        shutdown();
        region_ = region;
        src_w_ = src_w;
        src_h_ = src_h;
        out_w_ = out_w;
        out_h_ = out_h;
        scaled_ = (src_w_ != out_w_ || src_h_ != out_h_);

        if (!dev_.init(nullptr, true)) {
            err = "Failed to initialize Direct3D 11 device for Windows.Graphics.Capture";
            return false;
        }

        uint32_t max_mon_hz = 0u;
        for (const WgcMonitorRect& m : all_monitors) {
            if (!m.hmon) continue;
            const RECT isect{
                .left = std::max(region_.left, m.rect.left),
                .top = std::max(region_.top, m.rect.top),
                .right = std::min(region_.right, m.rect.right),
                .bottom = std::min(region_.bottom, m.rect.bottom),
            };
            if (isect.right <= isect.left || isect.bottom <= isect.top) continue;

            const uint32_t mon_hz = query_monitor_refresh_hz(m.hmon);
            // On Win11 24H2+, throttle redundant DWM frame-pool copies only when this monitor has a clean
            // integer skip factor >= 2 above 2x target_fps (with a +/- 0.5 vblank jitter margin).
            const int64_t min_interval_100ns = wgc_min_update_interval_100ns(target_fps, mon_hz);

            auto st = std::make_unique<MonitorStream>();
            st->src_x = static_cast<UINT>(isect.left - m.rect.left);
            st->src_y = static_cast<UINT>(isect.top - m.rect.top);
            st->dst_x = static_cast<UINT>(isect.left - region_.left);
            st->dst_y = static_cast<UINT>(isect.top - region_.top);
            st->copy_w = static_cast<UINT>(isect.right - isect.left);
            st->copy_h = static_cast<UINT>(isect.bottom - isect.top);
            st->refresh_hz = mon_hz;

            if (st->session.start(dev_.winrt_dev.get(), m.hmon, include_cursor, 2, min_interval_100ns,
                                  ABI::Windows::Graphics::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized,
                                  report_dirty_regions)) {
                max_mon_hz = std::max(max_mon_hz, mon_hz);
                streams_.push_back(std::move(st));
            }
        }

        if (streams_.empty()) {
            err = "Failed to start Windows.Graphics.Capture session for recording region";
            shutdown();
            return false;
        }
        primary_monitor_refresh_hz_ = (streams_.size() == 1u) ? streams_[0]->refresh_hz : max_mon_hz;
        single_monitor_full_cover_ = (streams_.size() == 1u &&
                                      streams_[0]->dst_x == 0u &&
                                      streams_[0]->dst_y == 0u &&
                                      streams_[0]->copy_w == src_w_ &&
                                      streams_[0]->copy_h == src_h_);
        direct_nv12_disabled_ = false;
        src_tex_valid_ = false;

        // Allocate the composite `src_tex_` eagerly only when multi-monitor compositing or dirty-rect
        // accumulation requires it; single-monitor direct NV12 / direct BGRA recordings keep it unallocated
        // unless a fallback path actually needs it (saving ~33 MiB VRAM at 4K).
        if ((!single_monitor_full_cover_ || report_dirty_regions) && !ensure_src_tex()) {
            err = "Failed to create WGC composite source texture";
            shutdown();
            return false;
        }
        return true;
    }

    void shutdown() noexcept {
        clear_direct_in_views();
        for (const auto& st : streams_) st->session.stop();
        streams_.clear();
        dirty_scratch_.clear();
        primary_monitor_refresh_hz_ = 0u;
        single_monitor_full_cover_ = false;
        direct_nv12_disabled_ = false;
        src_tex_valid_ = false;
        first_frame_nv12_staging_.reset();
        nv12_pool_.clear();
        nv12_cursor_ = 0;
        last_nv12_idx_.reset();
        reset_direct_nv12_processor();
        for (auto& stg : staging_nv12_tex_) stg.reset();
        pending_nv12_slot_.reset();
        next_nv12_write_slot_ = 0u;
        vp_direct_cpu_nv12_out_view_.reset();
        vp_cpu_nv12_out_view_.reset();
        cpu_nv12_tex_.reset();
        vp_nv12_.reset();
        vp_nv12_enum_.reset();
        vp_nv12_in_view_.reset();
        vp_bgra_.reset();
        vp_bgra_enum_.reset();
        vp_bgra_in_view_.reset();
        vp_bgra_out_view_.reset();
        scaled_bgra_tex_.reset();
        for (auto& stg : staging_tex_) stg.reset();
        staging_bgra_meta_ = {};
        pending_bgra_slot_.reset();
        next_bgra_write_slot_ = 0u;
        video_ctx_.reset();
        video_dev_.reset();
        src_tex_.reset();
        dev_.reset();
    }

    static constexpr uint32_t FIRST_FRAME_MAX_SIDE = 512u;

    [[nodiscard]] ID3D11Device* d3d_device() const noexcept { return dev_.d3d.get(); }
    [[nodiscard]] DWORD frame_bytes() const noexcept { return out_w_ * out_h_ * 4u; }
    [[nodiscard]] DWORD frame_bytes_nv12() const noexcept {
        return static_cast<DWORD>((static_cast<uint64_t>(out_w_) * out_h_ * 3ull) / 2ull);
    }
    [[nodiscard]] bool has_any_frame() const noexcept {
        return std::ranges::any_of(streams_, [](const auto& st) noexcept { return st && st->has_first_frame; });
    }
    [[nodiscard]] bool single_monitor_full_cover() const noexcept { return single_monitor_full_cover_; }
    [[nodiscard]] uint32_t primary_monitor_refresh_hz() const noexcept { return primary_monitor_refresh_hz_; }
    [[nodiscard]] int64_t latest_frame_arrived_ns() const noexcept {
        int64_t latest = 0;
        for (const auto& st : streams_) {
            if (st) latest = std::max(latest, st->session.last_frame_arrived_ns());
        }
        return latest;
    }
    [[nodiscard]] bool has_pending_cpu_nv12() const noexcept { return pending_nv12_slot_.has_value(); }
    [[nodiscard]] bool has_pending_cpu_bgra() const noexcept { return pending_bgra_slot_.has_value(); }
    [[nodiscard]] bool has_pending_first_frame_snapshot() const noexcept { return first_frame_nv12_staging_ != nullptr; }

    /// Waits briefly for each intersecting monitor to deliver its initial desktop frame so frame 0 is never black.
    /// When `defer_copy` is true on a single-monitor full-coverage recording, waits for the WGC frame-arrived
    /// event without copying into `src_tex_` so the direct NV12 / BGRA pipeline can consume frame 0 zero-copy.
    void wait_initial_frames(const std::atomic<bool>& stop_requested, DWORD timeout_ms = 600u,
                             bool defer_copy = false) {
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
        if (defer_copy && single_monitor_full_cover_ && streams_.size() == 1u) {
            MonitorStream& st = *streams_[0];
            if (HANDLE h = st.session.event_handle()) {
                while (!stop_requested.load(std::memory_order_acquire)) {
                    const ULONGLONG now = GetTickCount64();
                    if (now >= deadline) break;
                    const DWORD rem = static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 50u));
                    if (WaitForSingleObject(h, rem) == WAIT_OBJECT_0) {
                        st.has_first_frame = true;
                        break;
                    }
                }
            }
            return;
        }

        std::vector<HANDLE> handles;
        handles.reserve(streams_.size());

        while (!stop_requested.load(std::memory_order_acquire)) {
            size_t ready_count = 0;
            for (const auto& st : streams_) {
                if (drain_stream(*st)) st->has_first_frame = true;
                if (st->has_first_frame) ++ready_count;
            }
            if (ready_count >= streams_.size()) break;

            const ULONGLONG now = GetTickCount64();
            if (now >= deadline) break;

            handles.clear();
            for (const auto& st : streams_) {
                if (!st->has_first_frame) {
                    if (HANDLE h = st->session.event_handle()) handles.push_back(h);
                }
            }
            if (handles.empty()) break;

            const DWORD rem = static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, 50u));
            const DWORD cnt = static_cast<DWORD>(std::min<size_t>(handles.size(), MAXIMUM_WAIT_OBJECTS));
            (void)WaitForMultipleObjects(cnt, handles.data(), FALSE, rem);
        }
    }

    /// Drains any newly arrived frames from all monitor capture sessions onto `src_tex_` on the GPU.
    /// Returns true if at least one monitor delivered a new frame.
    [[nodiscard]] bool update_from_monitors() noexcept {
        bool any_changed = false;
        for (const auto& st : streams_) {
            if (drain_stream(*st)) any_changed = true;
        }
        return any_changed;
    }

    /// Drains queued WGC frames without allocating or copying into `src_tex_` (used when the encoder queue
    /// is full during single-monitor direct recording so DWM stays unblocked without allocating `src_tex_`).
    /// Returns true ONLY when `src_tex_` itself was updated with new pixels; sets `*out_got_new_frame` when
    /// any monitor delivered a WGC frame (even if discarded in direct mode).
    [[nodiscard]] bool drain_monitors_discard_if_direct(bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (single_monitor_full_cover_ && streams_.size() == 1u && (!src_tex_ || !src_tex_valid_)) {
            MonitorStream& st = *streams_[0];
            const bool got = st.session.consume_latest_frame([](ID3D11Texture2D*, ABI::Windows::Graphics::SizeInt32) noexcept {});
            if (st.session.pool_generation() != direct_in_view_pool_gen_) {
                clear_direct_in_views();
            }
            if (out_got_new_frame) *out_got_new_frame = got;
            // Frame was discarded without populating `src_tex_`; do not mark `src_tex_` dirty.
            return false;
        }
        const bool updated = update_from_monitors();
        if (out_got_new_frame) *out_got_new_frame = updated;
        return updated;
    }

    /// Drains newly arrived monitor frames using Win11 24H2+ WGC dirty rects when available,
    /// accumulating changed region-local bounds into `accum_src_dirty` (or setting `full_dirty = true`
    /// when dirty rects are unavailable or a monitor resized). Copies only the clipped dirty sub-rects
    /// into `src_tex_` instead of the full monitor intersection, and skips GPU copies when dirty rects
    /// lie entirely outside the capture region.
    [[nodiscard]] bool update_from_monitors_with_dirty(std::optional<RectI>& accum_src_dirty,
                                                       bool& full_dirty) noexcept {
        if (!ensure_src_tex()) return false;
        bool any_changed = false;
        for (const auto& st : streams_) {
            bool mon_dirty_valid = false;
            bool stream_changed = false;
            (void)st->session.consume_latest_frame_with_dirty(
                [&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
                    if (mon_dirty_valid && st->has_first_frame) {
                        const int s_left = static_cast<int>(st->src_x);
                        const int s_top = static_cast<int>(st->src_y);
                        const int s_right = s_left + static_cast<int>(st->copy_w);
                        const int s_bottom = s_top + static_cast<int>(st->copy_h);
                        const int d_left = static_cast<int>(st->dst_x);
                        const int d_top = static_cast<int>(st->dst_y);
                        constexpr size_t MAX_INDIVIDUAL_DIRTY_COPIES = 16u;
                        std::array<RectI, MAX_INDIVIDUAL_DIRTY_COPIES> clipped_rects{};
                        size_t clipped_count = 0u;
                        bool overflow = false;
                        std::optional<RectI> mon_bbox;
                        for (const RECT& r : dirty_scratch_) {
                            const int cl = std::max<int>(r.left, s_left);
                            const int ct = std::max<int>(r.top, s_top);
                            const int cr = std::min<int>(r.right, s_right);
                            const int cb = std::min<int>(r.bottom, s_bottom);
                            if (cr > cl && cb > ct) {
                                const RectI mon_r{.left = cl, .top = ct, .right = cr, .bottom = cb};
                                union_rect_i(accum_src_dirty, RectI{
                                    .left = (cl - s_left) + d_left,
                                    .top = (ct - s_top) + d_top,
                                    .right = (cr - s_left) + d_left,
                                    .bottom = (cb - s_top) + d_top,
                                });
                                union_rect_i(mon_bbox, mon_r);
                                if (clipped_count < MAX_INDIVIDUAL_DIRTY_COPIES) {
                                    clipped_rects[clipped_count++] = mon_r;
                                } else {
                                    overflow = true;
                                }
                                stream_changed = true;
                            }
                        }
                        if (!stream_changed) return;
                        src_tex_valid_ = true;
                        if (!overflow) {
                            for (size_t i = 0; i < clipped_count; ++i) {
                                const RectI& mr = clipped_rects[i];
                                wgc_detail::gpu_copy_clamped(
                                    dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                    static_cast<UINT>((mr.left - s_left) + d_left),
                                    static_cast<UINT>((mr.top - s_top) + d_top),
                                    tex, content_sz,
                                    static_cast<UINT>(mr.left),
                                    static_cast<UINT>(mr.top),
                                    static_cast<UINT>(mr.right - mr.left),
                                    static_cast<UINT>(mr.bottom - mr.top));
                            }
                        } else if (mon_bbox) {
                            wgc_detail::gpu_copy_clamped(
                                dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                static_cast<UINT>((mon_bbox->left - s_left) + d_left),
                                static_cast<UINT>((mon_bbox->top - s_top) + d_top),
                                tex, content_sz,
                                static_cast<UINT>(mon_bbox->left),
                                static_cast<UINT>(mon_bbox->top),
                                static_cast<UINT>(mon_bbox->right - mon_bbox->left),
                                static_cast<UINT>(mon_bbox->bottom - mon_bbox->top));
                        }
                        return;
                    }

                    st->has_first_frame = true;
                    full_dirty = true;
                    stream_changed = true;
                    src_tex_valid_ = true;
                    wgc_detail::gpu_copy_clamped(dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                                 st->dst_x, st->dst_y, tex, content_sz,
                                                 st->src_x, st->src_y, st->copy_w, st->copy_h);
                },
                dirty_scratch_, mon_dirty_valid);
            if (stream_changed) any_changed = true;
        }
        return any_changed;
    }

    /// Initializes the single-pass GPU BGRA -> NV12 + scaling VideoProcessor pipeline for zero-copy HW MF encoding.
    bool init_nv12_pipeline() {
        if (!nv12_pool_.empty() && vp_nv12_) return true;
        if (!ensure_nv12_processor()) return false;

        // Pre-allocate a small ring of NV12 textures so steady-state recording has zero GPU allocations.
        nv12_pool_.clear();
        nv12_cursor_ = 0;
        last_nv12_idx_.reset();
        nv12_pool_.reserve(24);
        for (int i = 0; i < 6; ++i) {
            if (!add_nv12_pool_slot()) break;
        }
        if (nv12_pool_.empty()) {
            release_nv12_pipeline();
            return false;
        }
        return true;
    }

    /// Releases the DXGI NV12 GPU texture pool (and the NV12 VideoProcessor if CPU NV12 readback is not active).
    /// Call when DXGI hardware encoding falls back to CPU recording so VRAM is freed immediately.
    void release_nv12_pipeline() noexcept {
        first_frame_nv12_staging_.reset();
        nv12_pool_.clear();
        nv12_cursor_ = 0;
        last_nv12_idx_.reset();
        if (!staging_nv12_tex_[0]) {
            clear_direct_in_views();
            reset_direct_nv12_processor();
            vp_nv12_.reset();
            vp_nv12_enum_.reset();
            vp_nv12_in_view_.reset();
        }
    }

    /// Re-snapshots `idle_refs` for pooled NV12 slot `slot_idx` right after the caller caches a persistent
    /// external reference (e.g. a pooled `IMFMediaBuffer` via `MFCreateDXGISurfaceBuffer`) while idle.
    void recalibrate_nv12_slot_idle_refs(size_t slot_idx) noexcept {
        if (slot_idx < nv12_pool_.size() && nv12_pool_[slot_idx].tex) {
            nv12_pool_[slot_idx].idle_refs = current_ref_count(nv12_pool_[slot_idx].tex.get());
        }
    }

    /// Runs GPU BGRA -> NV12 (plus scaling if `scale_pct < 100`) and returns a free pooled `Nv12FrameRef`.
    /// When `changed == false` and a previous NV12 frame exists:
    ///   - If `allow_shared_static` is true, returns the immutable previous NV12 slot directly with zero GPU
    ///     copy so the caller can attach its read-only `IMFMediaBuffer` to a separate `IMFSample` (preventing
    ///     VRAM `CopyResource` and pool growth while in-flight samples keep `ext_free(prev_idx)` false).
    ///   - Otherwise (fallback), reuses `prev_idx` when idle or falls back to a VRAM `CopyResource`.
    template <typename ExternalFreeFn>
    [[nodiscard]] std::optional<Nv12FrameRef> render_nv12_frame(bool changed, ExternalFreeFn&& ext_free,
                                                                bool allow_shared_static = true) {
        if (!vp_nv12_ || !video_ctx_ || nv12_pool_.empty()) return std::nullopt;

        if (!changed && last_nv12_idx_.has_value() && *last_nv12_idx_ < nv12_pool_.size()) {
            const size_t prev_idx = *last_nv12_idx_;
            const Nv12Slot& prev = nv12_pool_[prev_idx];
            if (prev.tex) {
                if (allow_shared_static ||
                    (current_ref_count(prev.tex.get()) <= prev.idle_refs && ext_free(prev_idx))) {
                    return Nv12FrameRef{.tex = prev.tex.get(), .slot_idx = prev_idx, .reused_static = true};
                }
                if (dev_.ctx) {
                    const wil::com_ptr<ID3D11Texture2D> prev_tex = prev.tex;
                    const auto dst_idx = acquire_free_nv12_slot(ext_free);
                    if (!dst_idx) return std::nullopt;
                    const Nv12Slot& dst = nv12_pool_[*dst_idx];
                    dev_.ctx->CopyResource(dst.tex.get(), prev_tex.get());
                    dev_.ctx->Flush();
                    last_nv12_idx_ = *dst_idx;
                    return Nv12FrameRef{.tex = dst.tex.get(), .slot_idx = *dst_idx, .reused_static = false};
                }
            }
        }

        if (!ensure_vp_nv12_in_view()) return std::nullopt;
        const auto slot_idx = acquire_free_nv12_slot(ext_free);
        if (!slot_idx) return std::nullopt;
        const Nv12Slot& slot = nv12_pool_[*slot_idx];

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vp_nv12_in_view_.get();

        if (FAILED(video_ctx_->VideoProcessorBlt(vp_nv12_.get(), slot.out_view.get(), 0, 1, &stream))) {
            return std::nullopt;
        }
        // Kick off GPU work immediately so the async MF encoder thread sees the completed NV12 surface without delay.
        if (dev_.ctx) dev_.ctx->Flush();
        last_nv12_idx_ = *slot_idx;
        return Nv12FrameRef{.tex = slot.tex.get(), .slot_idx = *slot_idx, .reused_static = false};
    }

    /// Fused drain + NV12 render for `DxgiNv12` mode. On single-monitor full-coverage recordings when
    /// `allow_direct` is true, runs `VideoProcessorBlt` directly from WGC's frame-pool texture into the
    /// pooled NV12 surface, eliminating `src_tex_` and full-frame VRAM copies.
    template <typename ExternalFreeFn>
    [[nodiscard]] std::optional<Nv12FrameRef> update_and_render_nv12_frame(
        bool& surface_dirty, bool allow_direct, ExternalFreeFn&& ext_free,
        bool allow_shared_static = true, bool* out_got_new_frame = nullptr) {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (allow_direct && !direct_nv12_disabled_ && single_monitor_full_cover_ &&
            streams_.size() == 1u && vp_nv12_ && video_ctx_ && !nv12_pool_.empty()) {
            std::optional<Nv12FrameRef> direct_res;
            bool pool_exhausted = false;
            MonitorStream& st = *streams_[0];
            (void)st.session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
                if (out_got_new_frame) *out_got_new_frame = true;
                const auto slot_idx = acquire_free_nv12_slot(ext_free);
                if (!slot_idx) {
                    // All 24 NV12 pool slots are currently in flight inside the encoder; drop cleanly
                    // without lazily allocating `src_tex_` for a wasted copy.
                    pool_exhausted = true;
                    return;
                }
                Nv12Slot& slot = nv12_pool_[*slot_idx];
                if (direct_nv12_blt_to_slot(tex, content_sz, st, slot)) {
                    if (dev_.ctx) dev_.ctx->Flush();
                    last_nv12_idx_ = *slot_idx;
                    direct_res = Nv12FrameRef{.tex = slot.tex.get(), .slot_idx = *slot_idx, .reused_static = false};
                    src_tex_valid_ = false;
                    surface_dirty = false;
                    return;
                }
                // Fallback: preserve the newly arrived WGC frame in `src_tex_` for standard rendering.
                if (ensure_src_tex()) {
                    wgc_detail::gpu_copy_clamped(dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                                 st.dst_x, st.dst_y, tex, content_sz,
                                                 st.src_x, st.src_y, st.copy_w, st.copy_h);
                    src_tex_valid_ = true;
                    surface_dirty = true;
                }
            });
            if (st.session.pool_generation() != direct_in_view_pool_gen_) {
                clear_direct_in_views();
            }
            if (direct_res) return direct_res;
            if (pool_exhausted) return std::nullopt;
        } else if (update_from_monitors()) {
            if (out_got_new_frame) *out_got_new_frame = true;
            surface_dirty = true;
        }

        // Never lazily allocate/render an unpopulated or stale `src_tex_` when a valid previous NV12
        // frame already exists (e.g. after a direct-mode queue_full discard).
        const bool can_render_from_src = surface_dirty && (src_tex_valid_ || !last_nv12_idx_.has_value());
        const auto rendered = render_nv12_frame(can_render_from_src, ext_free, allow_shared_static);
        if (rendered) surface_dirty = false;
        return rendered;
    }

    /// Initializes the double-buffered GPU BGRA -> NV12 + NV12 staging readback pipeline for SW / WMV MF encoding.
    /// Cuts PCIe readback bandwidth, memcpy volume, and buffer pool RAM by 62.5% compared to 32bpp RGB32.
    bool init_cpu_nv12_pipeline() {
        if (staging_nv12_tex_[0] && staging_nv12_tex_[1] && cpu_nv12_tex_ && vp_cpu_nv12_out_view_ && vp_nv12_) {
            return true;
        }
        if (out_w_ == 0u || out_h_ == 0u || (out_w_ & 1u) != 0u || (out_h_ & 1u) != 0u) return false;
        if (!ensure_nv12_processor()) return false;

        D3D11_TEXTURE2D_DESC td{};
        td.Width = out_w_;
        td.Height = out_h_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;
        if (FAILED(dev_.d3d->CreateTexture2D(&td, nullptr, &cpu_nv12_tex_)) || !cpu_nv12_tex_) {
            release_cpu_nv12_pipeline();
            return false;
        }

        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(video_dev_->CreateVideoProcessorOutputView(
                cpu_nv12_tex_.get(), vp_nv12_enum_.get(), &ovd, &vp_cpu_nv12_out_view_)) || !vp_cpu_nv12_out_view_) {
            release_cpu_nv12_pipeline();
            return false;
        }

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = out_w_;
        sd.Height = out_h_;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& stg : staging_nv12_tex_) {
            if (FAILED(dev_.d3d->CreateTexture2D(&sd, nullptr, &stg)) || !stg) {
                release_cpu_nv12_pipeline();
                return false;
            }
        }
        pending_nv12_slot_.reset();
        next_nv12_write_slot_ = 0u;
        return true;
    }

    void release_cpu_nv12_pipeline() noexcept {
        for (auto& stg : staging_nv12_tex_) stg.reset();
        pending_nv12_slot_.reset();
        next_nv12_write_slot_ = 0u;
        vp_direct_cpu_nv12_out_view_.reset();
        vp_cpu_nv12_out_view_.reset();
        cpu_nv12_tex_.reset();
        if (nv12_pool_.empty()) {
            clear_direct_in_views();
            reset_direct_nv12_processor();
            vp_nv12_.reset();
            vp_nv12_enum_.reset();
            vp_nv12_in_view_.reset();
        }
    }

    /// Asynchronously submits GPU BGRA -> NV12 conversion + copy into a free staging slot and flushes,
    /// without blocking on `Map()`. Call `readback_cpu_nv12_pipelined()` on the next frame to read it out.
    bool prime_cpu_nv12() noexcept {
        if (pending_nv12_slot_.has_value()) return true;
        const uint8_t write_slot = next_nv12_write_slot_;
        if (!submit_cpu_nv12_from_src(write_slot)) return false;
        pending_nv12_slot_ = write_slot;
        next_nv12_write_slot_ = static_cast<uint8_t>(write_slot ^ 1u);
        return true;
    }

    /// Drains monitors and asynchronously primes a staging NV12 slot (bypassing `src_tex_` on single-monitor).
    bool update_and_prime_cpu_nv12(bool& surface_dirty, bool allow_direct,
                                   bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (pending_nv12_slot_.has_value()) return true;
        const uint8_t write_slot = next_nv12_write_slot_;
        if (!update_and_submit_cpu_nv12(write_slot, surface_dirty, allow_direct, out_got_new_frame)) return false;
        pending_nv12_slot_ = write_slot;
        next_nv12_write_slot_ = static_cast<uint8_t>(write_slot ^ 1u);
        return true;
    }

    /// Ping-pong double-buffered NV12 readback: if `submit_new` is true (or a fresh WGC frame arrives),
    /// submits the new frame's GPU conversion + DMA into the alternate staging slot BEFORE mapping the
    /// already-pending staging slot, overlapping frame N's GPU/DMA work with frame N-1's CPU copy/encode.
    bool update_and_readback_cpu_nv12_pipelined(bool& surface_dirty, bool allow_direct,
                                                uint8_t* dst, size_t dst_size,
                                                bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (!pending_nv12_slot_.has_value()) return false;
        const uint8_t read_slot = *pending_nv12_slot_;
        const auto write_slot = static_cast<uint8_t>(read_slot ^ 1u);

        if (update_and_submit_cpu_nv12(write_slot, surface_dirty, allow_direct, out_got_new_frame)) {
            pending_nv12_slot_ = write_slot;
        } else {
            pending_nv12_slot_.reset();
        }
        next_nv12_write_slot_ = read_slot;
        return map_cpu_nv12_slot_into(read_slot, dst, dst_size);
    }

    /// Synchronous single-frame fallback: runs GPU BGRA -> NV12 and copies tightly packed NV12 into `dst`.
    bool readback_cpu_nv12_into(uint8_t* dst, size_t dst_size) noexcept {
        const uint8_t slot = next_nv12_write_slot_;
        if (!submit_cpu_nv12_from_src(slot)) return false;
        pending_nv12_slot_.reset();
        next_nv12_write_slot_ = static_cast<uint8_t>(slot ^ 1u);
        return map_cpu_nv12_slot_into(slot, dst, dst_size);
    }

    /// Ensures double-buffered CPU BGRA staging pipeline is ready (uses GPU VideoProcessor scaling when `scaled_`, with CPU fallback).
    bool init_cpu_pipeline(std::string& err) {
        if (staging_tex_[0] && staging_tex_[1]) return true;

        if (scaled_ && !vp_bgra_) {
            if (ensure_video_interfaces() &&
                create_video_processor(DXGI_FORMAT_B8G8R8A8_UNORM, vp_bgra_enum_, vp_bgra_, vp_bgra_in_view_, false)) {
                D3D11_TEXTURE2D_DESC od{};
                od.Width = out_w_;
                od.Height = out_h_;
                od.MipLevels = 1;
                od.ArraySize = 1;
                od.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                od.SampleDesc.Count = 1;
                od.Usage = D3D11_USAGE_DEFAULT;
                od.BindFlags = D3D11_BIND_RENDER_TARGET;
                if (SUCCEEDED(dev_.d3d->CreateTexture2D(&od, nullptr, &scaled_bgra_tex_)) && scaled_bgra_tex_) {
                    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                    if (FAILED(video_dev_->CreateVideoProcessorOutputView(
                            scaled_bgra_tex_.get(), vp_bgra_enum_.get(), &ovd, &vp_bgra_out_view_))) {
                        scaled_bgra_tex_.reset();
                        vp_bgra_.reset();
                        vp_bgra_enum_.reset();
                        vp_bgra_in_view_.reset();
                    }
                }
            }
        }

        const bool gpu_scaled = scaled_ && scaled_bgra_tex_ && vp_bgra_ && vp_bgra_out_view_;
        const UINT stg_w = (!scaled_ || gpu_scaled) ? out_w_ : src_w_;
        const UINT stg_h = (!scaled_ || gpu_scaled) ? out_h_ : src_h_;

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = stg_w;
        sd.Height = stg_h;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        for (auto& stg : staging_tex_) {
            if (FAILED(dev_.d3d->CreateTexture2D(&sd, nullptr, &stg)) || !stg) {
                for (auto& s : staging_tex_) s.reset();
                err = "Failed to create D3D11 staging texture";
                return false;
            }
        }
        staging_uses_cpu_scale_ = scaled_ && !gpu_scaled;
        staging_bgra_meta_ = {};
        pending_bgra_slot_.reset();
        next_bgra_write_slot_ = 0u;
        return true;
    }

    /// Builds an opaque 32bpp top-down BGRA thumbnail raster downsampled so `max(w, h) <= max_side`
    /// (preserving `target_w × target_h` output bounds without upscaling).
    [[nodiscard]] static std::optional<ui::Raster> make_thumbnail_from_bgra(
        const uint8_t* src, uint32_t src_w, uint32_t src_h, uint32_t src_pitch,
        uint32_t target_w, uint32_t target_h, uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        const size_t min_pitch = static_cast<size_t>(src_w) * 4u;
        if (!src || src_w == 0u || src_h == 0u || target_w == 0u || target_h == 0u || src_pitch < min_pitch) {
            return std::nullopt;
        }
        const auto [tw, th] = ui::fit_scaled_size(target_w, target_h, max_side);
        if (tw == 0u || th == 0u) return std::nullopt;

        ui::Raster thumb;
        thumb.w = tw;
        thumb.h = th;
        thumb.pixels.resize_for_overwrite(static_cast<size_t>(tw) * th * 4u);

        if (src_w == tw && src_h == th) {
            const size_t dst_stride = static_cast<size_t>(tw) * 4u;
            for (UINT y = 0; y < th; ++y) {
                const uint8_t* srow = src + (static_cast<size_t>(y) * src_pitch);
                uint8_t* drow = thumb.pixels.data() + (static_cast<size_t>(y) * dst_stride);
                copy_bgra_opaque_row(srow, drow, tw);
            }
        } else {
            wgc_detail::cpu_scale_bgra_bilinear(src, src_w, src_h, src_pitch, thumb.pixels.data(), tw, th);
        }
        return thumb;
    }

    [[nodiscard]] static std::optional<ui::Raster> make_thumbnail_from_bgra(
        const uint8_t* src, uint32_t w, uint32_t h, uint32_t src_pitch,
        uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        return make_thumbnail_from_bgra(src, w, h, src_pitch, w, h, max_side);
    }

    /// Builds an opaque 32bpp top-down BGRA thumbnail raster (`max(w, h) <= max_side`) directly from a
    /// BT.709 limited-range NV12 surface in a single downsampling pass (no extra VideoProcessor or BGRA copy).
    [[nodiscard]] static std::optional<ui::Raster> make_thumbnail_from_nv12(
        const uint8_t* y_plane, uint32_t y_pitch,
        const uint8_t* uv_plane, uint32_t uv_pitch,
        uint32_t src_w, uint32_t src_h,
        uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        if (!y_plane || !uv_plane || src_w < 2u || src_h < 2u || y_pitch < src_w || uv_pitch < src_w) {
            return std::nullopt;
        }
        const auto [tw, th] = ui::fit_scaled_size(src_w, src_h, max_side);
        if (tw == 0u || th == 0u) return std::nullopt;

        ui::Raster thumb;
        thumb.w = tw;
        thumb.h = th;
        thumb.pixels.resize_for_overwrite(static_cast<size_t>(tw) * th * 4u);

        const size_t dst_stride = static_cast<size_t>(tw) * 4u;
        const uint32_t max_uv_x = (src_w / 2u) - 1u;
        const uint32_t max_uv_y = (src_h / 2u) - 1u;
        for (uint32_t dy = 0; dy < th; ++dy) {
            const uint32_t sy = std::min<uint32_t>(
                static_cast<uint32_t>((static_cast<uint64_t>(dy) * src_h) / th), src_h - 1u);
            const uint32_t uv_y = std::min<uint32_t>(sy >> 1u, max_uv_y);
            const uint8_t* y_row = y_plane + (static_cast<size_t>(sy) * y_pitch);
            const uint8_t* uv_row = uv_plane + (static_cast<size_t>(uv_y) * uv_pitch);
            uint8_t* dst_row = thumb.pixels.data() + (static_cast<size_t>(dy) * dst_stride);
            for (uint32_t dx = 0; dx < tw; ++dx) {
                const uint32_t sx = std::min<uint32_t>(
                    static_cast<uint32_t>((static_cast<uint64_t>(dx) * src_w) / tw), src_w - 1u);
                const uint32_t uv_x = std::min<uint32_t>(sx >> 1u, max_uv_x);
                const int c = static_cast<int>(y_row[sx]) - 16;
                const int d = static_cast<int>(uv_row[static_cast<size_t>(uv_x) * 2u]) - 128;
                const int e = static_cast<int>(uv_row[(static_cast<size_t>(uv_x) * 2u) + 1u]) - 128;
                const int y_scaled = 76309 * c;
                const int r = (y_scaled + (117489 * e) + 32768) / 65536;
                const int g = (y_scaled - (13975 * d) - (34925 * e) + 32768) / 65536;
                const int b = (y_scaled + (138438 * d) + 32768) / 65536;
                uint8_t* o = dst_row + (static_cast<size_t>(dx) * 4u);
                o[0] = static_cast<uint8_t>(std::clamp(b, 0, 255));
                o[1] = static_cast<uint8_t>(std::clamp(g, 0, 255));
                o[2] = static_cast<uint8_t>(std::clamp(r, 0, 255));
                o[3] = 255u;
            }
        }
        return thumb;
    }

    [[nodiscard]] static std::optional<ui::Raster> make_thumbnail_from_nv12(
        const uint8_t* packed_nv12, uint32_t w, uint32_t h,
        uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        if (!packed_nv12 || w < 2u || h < 2u) return std::nullopt;
        return make_thumbnail_from_nv12(
            packed_nv12, w, packed_nv12 + (static_cast<size_t>(w) * h), w, w, h, max_side);
    }

    /// Asynchronously submits a one-shot NV12 staging copy of `nv12_tex` for the corner-toast thumbnail
    /// without spinning up an extra `ID3D11VideoProcessor` or blocking `t0`.
    bool submit_first_frame_nv12_snapshot(ID3D11Texture2D* nv12_tex) noexcept {
        if (!dev_.d3d || !dev_.ctx || !nv12_tex || out_w_ < 2u || out_h_ < 2u) return false;
        first_frame_nv12_staging_.reset();
        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = out_w_;
        sd.Height = out_h_;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_NV12;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_.d3d->CreateTexture2D(&sd, nullptr, &first_frame_nv12_staging_)) || !first_frame_nv12_staging_) {
            return false;
        }
        dev_.ctx->CopyResource(first_frame_nv12_staging_.get(), nv12_tex);
        dev_.ctx->Flush();
        return true;
    }

    /// Maps the previously submitted one-shot NV12 thumbnail snapshot, converts it to a `<= max_side`
    /// BGRA thumbnail, and releases the temporary staging texture immediately.
    [[nodiscard]] std::optional<ui::Raster> finish_first_frame_nv12_snapshot(uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        if (!dev_.ctx || !first_frame_nv12_staging_) return std::nullopt;
        const wil::com_ptr<ID3D11Texture2D> stg = std::move(first_frame_nv12_staging_);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dev_.ctx->Map(stg.get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return std::nullopt;
        }
        const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(stg.get(), 0); });
        const auto* base = static_cast<const uint8_t*>(mapped.pData);
        return make_thumbnail_from_nv12(
            base, mapped.RowPitch, base + (static_cast<size_t>(out_h_) * mapped.RowPitch), mapped.RowPitch,
            out_w_, out_h_, max_side);
    }

    /// Asynchronously submits the current composed GPU frame (or only its `dirty_rect` sub-region when
    /// `!full_dirty && !staging_uses_cpu_scale_`) into a free BGRA staging slot and flushes.
    bool prime_cpu_bgra(bool full_dirty = true, std::optional<RectI> dirty_rect = std::nullopt) noexcept {
        if (pending_bgra_slot_.has_value()) return true;
        const uint8_t write_slot = next_bgra_write_slot_;
        bool partial = false;
        std::optional<RectI> clamped = dirty_rect;
        if (!submit_cpu_bgra_from_src(write_slot, full_dirty, dirty_rect, &partial, &clamped)) return false;
        staging_bgra_meta_[write_slot] = PendingBgraMeta{
            .full_dirty = full_dirty,
            .dirty_rect = clamped,
            .partial_staging = partial,
        };
        pending_bgra_slot_ = write_slot;
        next_bgra_write_slot_ = static_cast<uint8_t>(write_slot ^ 1u);
        return true;
    }

    /// Ping-pong double-buffered BGRA readback: submits `submit_new` into the alternate staging slot BEFORE
    /// mapping the already-pending staging slot, overlapping frame N's GPU/DMA with frame N-1's CPU copy/encode.
    /// When `out_read_packed_crop` is non-null and the pending slot used a partial dirty-rect PCIe readback,
    /// copies only the dirty sub-rect tightly packed into `dst` (stride `crop_w * 4`) and sets `*out_read_packed_crop = true`.
    bool readback_cpu_bgra_pipelined(bool submit_new,
                                     bool next_full_dirty,
                                     std::optional<RectI> next_dirty_rect,
                                     uint8_t* dst, uint32_t dst_stride,
                                     bool* out_read_full_dirty = nullptr,
                                     std::optional<RectI>* out_read_dirty_rect = nullptr,
                                     bool* out_read_packed_crop = nullptr) noexcept {
        if (!pending_bgra_slot_.has_value()) return false;
        const uint8_t read_slot = *pending_bgra_slot_;
        const PendingBgraMeta read_meta = staging_bgra_meta_[read_slot];
        const auto write_slot = static_cast<uint8_t>(read_slot ^ 1u);

        bool next_partial = false;
        std::optional<RectI> next_clamped = next_dirty_rect;
        if (submit_new && submit_cpu_bgra_from_src(write_slot, next_full_dirty, next_dirty_rect, &next_partial, &next_clamped)) {
            staging_bgra_meta_[write_slot] = PendingBgraMeta{
                .full_dirty = next_full_dirty,
                .dirty_rect = next_clamped,
                .partial_staging = next_partial,
            };
            pending_bgra_slot_ = write_slot;
        } else {
            pending_bgra_slot_.reset();
        }
        next_bgra_write_slot_ = read_slot;
        bool packed_crop = false;
        if (!map_cpu_bgra_slot_into(read_slot, dst, dst_stride, read_meta, out_read_packed_crop != nullptr, packed_crop)) {
            return false;
        }
        if (out_read_full_dirty) *out_read_full_dirty = read_meta.full_dirty;
        if (out_read_dirty_rect) *out_read_dirty_rect = read_meta.dirty_rect;
        if (out_read_packed_crop) *out_read_packed_crop = packed_crop;
        return true;
    }

    /// Drains monitors and asynchronously primes a BGRA staging slot (bypassing `src_tex_` on unscaled single-monitor).
    bool update_and_prime_cpu_bgra(bool& surface_dirty, bool allow_direct,
                                   bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (pending_bgra_slot_.has_value()) return true;
        const uint8_t write_slot = next_bgra_write_slot_;
        if (!update_and_submit_cpu_bgra(write_slot, surface_dirty, allow_direct, out_got_new_frame)) return false;
        staging_bgra_meta_[write_slot] = PendingBgraMeta{.full_dirty = true, .dirty_rect = std::nullopt, .partial_staging = false};
        pending_bgra_slot_ = write_slot;
        next_bgra_write_slot_ = static_cast<uint8_t>(write_slot ^ 1u);
        return true;
    }

    /// Ping-pong double-buffered BGRA readback with fused monitor drain (for `CpuRgb32` mode).
    bool update_and_readback_cpu_bgra_pipelined(bool& surface_dirty, bool allow_direct,
                                                uint8_t* dst, uint32_t dst_stride,
                                                bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (!pending_bgra_slot_.has_value()) return false;
        const uint8_t read_slot = *pending_bgra_slot_;
        const auto write_slot = static_cast<uint8_t>(read_slot ^ 1u);

        if (update_and_submit_cpu_bgra(write_slot, surface_dirty, allow_direct, out_got_new_frame)) {
            staging_bgra_meta_[write_slot] = PendingBgraMeta{.full_dirty = true, .dirty_rect = std::nullopt, .partial_staging = false};
            pending_bgra_slot_ = write_slot;
        } else {
            pending_bgra_slot_.reset();
        }
        next_bgra_write_slot_ = read_slot;
        const PendingBgraMeta full_meta{};
        bool unused_packed = false;
        return map_cpu_bgra_slot_into(read_slot, dst, dst_stride, full_meta, false, unused_packed);
    }

    /// Synchronous single-frame fallback: reads the current composed GPU frame directly into `dst`.
    bool readback_cpu_bgra_into(uint8_t* dst, uint32_t dst_stride) noexcept {
        const uint8_t slot = next_bgra_write_slot_;
        if (!submit_cpu_bgra_from_src(slot)) return false;
        pending_bgra_slot_.reset();
        next_bgra_write_slot_ = static_cast<uint8_t>(slot ^ 1u);
        const PendingBgraMeta full_meta{};
        bool unused_packed = false;
        return map_cpu_bgra_slot_into(slot, dst, dst_stride, full_meta, false, unused_packed);
    }

    /// Captures a one-shot downsampled `ui::Raster` thumbnail (`max(w, h) <= max_side`, opaque BGRA)
    /// from `src_tex_` without spinning up a throwaway `ID3D11VideoProcessor`.
    [[nodiscard]] std::optional<ui::Raster> copy_first_frame(uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        if (!dev_.d3d || !dev_.ctx || !src_tex_ || src_w_ == 0u || src_h_ == 0u || out_w_ == 0u || out_h_ == 0u) {
            return std::nullopt;
        }

        D3D11_TEXTURE2D_DESC sd{};
        sd.Width = src_w_;
        sd.Height = src_h_;
        sd.MipLevels = 1;
        sd.ArraySize = 1;
        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        wil::com_ptr<ID3D11Texture2D> tmp;
        if (FAILED(dev_.d3d->CreateTexture2D(&sd, nullptr, &tmp)) || !tmp) return std::nullopt;

        dev_.ctx->CopyResource(tmp.get(), src_tex_.get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dev_.ctx->Map(tmp.get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) return std::nullopt;
        const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(tmp.get(), 0); });

        return make_thumbnail_from_bgra(
            static_cast<const uint8_t*>(mapped.pData), src_w_, src_h_, mapped.RowPitch,
            out_w_, out_h_, max_side);
    }

private:
    struct MonitorStream {
        wgc_detail::MonitorCaptureSession session;
        UINT src_x = 0;
        UINT src_y = 0;
        UINT dst_x = 0;
        UINT dst_y = 0;
        UINT copy_w = 0;
        UINT copy_h = 0;
        uint32_t refresh_hz = 0;
        bool has_first_frame = false;
    };

    [[nodiscard]] static uint32_t query_monitor_refresh_hz(HMONITOR hmon) noexcept {
        if (!hmon) return 0u;
        MONITORINFOEXW mi{};
        mi.cbSize = sizeof(mi);
        if (!GetMonitorInfoW(hmon, &mi)) return 0u;
        DEVMODEW dm{};
        dm.dmSize = sizeof(dm);
        if (!EnumDisplaySettingsW(mi.szDevice, ENUM_CURRENT_SETTINGS, &dm)) return 0u;
        return (dm.dmDisplayFrequency >= 20u && dm.dmDisplayFrequency <= 1000u) ? dm.dmDisplayFrequency : 0u;
    }

    struct Nv12Slot {
        wil::com_ptr<ID3D11Texture2D> tex;
        wil::com_ptr<ID3D11VideoProcessorOutputView> out_view;
        wil::com_ptr<ID3D11VideoProcessorOutputView> direct_out_view;
        ULONG idle_refs = 2;
    };

    struct PendingBgraMeta {
        bool full_dirty = true;
        std::optional<RectI> dirty_rect;
        bool partial_staging = false;
    };

    struct CachedDirectInView {
        ID3D11Texture2D* tex = nullptr;
        ID3D11VideoProcessorEnumerator* vp_enum = nullptr;
        wil::com_ptr<ID3D11VideoProcessorInputView> view;
    };

    static ULONG current_ref_count(IUnknown* p) noexcept {
        if (!p) return 0;
        p->AddRef();
        return p->Release();
    }

    bool ensure_src_tex() noexcept {
        if (src_tex_) return true;
        if (!dev_.d3d || !dev_.ctx || src_w_ == 0u || src_h_ == 0u) return false;
        D3D11_TEXTURE2D_DESC src_desc{};
        src_desc.Width = src_w_;
        src_desc.Height = src_h_;
        src_desc.MipLevels = 1;
        src_desc.ArraySize = 1;
        src_desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        src_desc.SampleDesc.Count = 1;
        src_desc.Usage = D3D11_USAGE_DEFAULT;
        src_desc.BindFlags = static_cast<UINT>(D3D11_BIND_RENDER_TARGET) | static_cast<UINT>(D3D11_BIND_SHADER_RESOURCE);
        if (FAILED(dev_.d3d->CreateTexture2D(&src_desc, nullptr, &src_tex_)) || !src_tex_) {
            return false;
        }
        // Clear dead-space pixels to opaque black once.
        wil::com_ptr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(dev_.d3d->CreateRenderTargetView(src_tex_.get(), nullptr, &rtv)) && rtv) {
            constexpr std::array<float, 4> black = {0.0f, 0.0f, 0.0f, 1.0f};
            dev_.ctx->ClearRenderTargetView(rtv.get(), black.data());
        }
        return true;
    }

    bool ensure_vp_in_view(ID3D11VideoProcessorEnumerator* vp_enum,
                           wil::com_ptr<ID3D11VideoProcessorInputView>& view) noexcept {
        if (view) return true;
        if (!vp_enum || !video_dev_ || !ensure_src_tex()) return false;
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;
        return SUCCEEDED(video_dev_->CreateVideoProcessorInputView(src_tex_.get(), vp_enum, &ivd, &view)) &&
               view != nullptr;
    }

    bool ensure_vp_nv12_in_view() noexcept {
        return ensure_vp_in_view(vp_nv12_enum_.get(), vp_nv12_in_view_);
    }

    bool ensure_vp_bgra_in_view() noexcept {
        return ensure_vp_in_view(vp_bgra_enum_.get(), vp_bgra_in_view_);
    }

    void clear_direct_in_views() noexcept {
        direct_in_views_.clear();
        direct_in_view_tex_w_ = 0;
        direct_in_view_tex_h_ = 0;
    }

    [[nodiscard]] ID3D11VideoProcessorInputView* get_or_create_direct_in_view(
        ID3D11Texture2D* wgc_tex, ID3D11VideoProcessorEnumerator* use_enum,
        UINT tex_w, UINT tex_h, uint64_t pool_gen) noexcept {
        if (!wgc_tex || !use_enum || !video_dev_) return nullptr;
        if (direct_in_view_pool_gen_ != pool_gen ||
            direct_in_view_tex_w_ != tex_w ||
            direct_in_view_tex_h_ != tex_h) {
            direct_in_views_.clear();
            direct_in_view_pool_gen_ = pool_gen;
            direct_in_view_tex_w_ = tex_w;
            direct_in_view_tex_h_ = tex_h;
        }
        for (const CachedDirectInView& e : direct_in_views_) {
            if (e.tex == wgc_tex && e.vp_enum == use_enum && e.view) {
                return e.view.get();
            }
        }
        // WGC rotates through num_buffers = 2 textures; cap cache at 4 so unexpected pool changes never leak views.
        if (direct_in_views_.size() >= 4u) {
            direct_in_views_.clear();
        }
        D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
        ivd.FourCC = 0;
        ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
        ivd.Texture2D.MipSlice = 0;
        ivd.Texture2D.ArraySlice = 0;
        wil::com_ptr<ID3D11VideoProcessorInputView> in_view;
        if (FAILED(video_dev_->CreateVideoProcessorInputView(wgc_tex, use_enum, &ivd, &in_view)) || !in_view) {
            return nullptr;
        }
        ID3D11VideoProcessorInputView* raw = in_view.get();
        try {
            direct_in_views_.push_back(CachedDirectInView{
                .tex = wgc_tex,
                .vp_enum = use_enum,
                .view = std::move(in_view),
            });
        } catch (...) {
            return nullptr;
        }
        return raw;
    }

    bool drain_stream(MonitorStream& st) noexcept {
        if (!ensure_src_tex()) return false;
        return st.session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
            wgc_detail::gpu_copy_clamped(dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                         st.dst_x, st.dst_y, tex, content_sz,
                                         st.src_x, st.src_y, st.copy_w, st.copy_h);
            src_tex_valid_ = true;
        });
    }

    bool ensure_video_interfaces() noexcept {
        if (video_dev_ && video_ctx_) return true;
        if (!dev_.d3d || !dev_.ctx) return false;
        video_dev_ = dev_.d3d.try_query<ID3D11VideoDevice>();
        video_ctx_ = dev_.ctx.try_query<ID3D11VideoContext>();
        return video_dev_ && video_ctx_;
    }

    bool ensure_nv12_processor() noexcept {
        if (vp_nv12_ && vp_nv12_enum_) return true;
        if (!ensure_video_interfaces()) return false;
        return create_video_processor(DXGI_FORMAT_NV12, vp_nv12_enum_, vp_nv12_, vp_nv12_in_view_, true);
    }

    void reset_direct_nv12_processor() noexcept {
        clear_direct_in_views();
        for (Nv12Slot& s : nv12_pool_) {
            if (s.direct_out_view && s.tex) {
                const ULONG before = current_ref_count(s.tex.get());
                s.direct_out_view.reset();
                const ULONG after = current_ref_count(s.tex.get());
                if (before > after && s.idle_refs >= (before - after)) {
                    s.idle_refs -= (before - after);
                }
            } else {
                s.direct_out_view.reset();
            }
        }
        vp_direct_cpu_nv12_out_view_.reset();
        direct_vp_nv12_.reset();
        direct_vp_nv12_enum_.reset();
        direct_vp_in_w_ = 0;
        direct_vp_in_h_ = 0;
    }

    bool ensure_direct_nv12_processor(UINT in_w, UINT in_h, const MonitorStream& st) noexcept {
        if (direct_vp_nv12_ && direct_vp_nv12_enum_ &&
            direct_vp_in_w_ == in_w && direct_vp_in_h_ == in_h) {
            return true;
        }
        reset_direct_nv12_processor();
        if (!ensure_video_interfaces()) return false;

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = in_w;
        desc.InputHeight = in_h;
        desc.OutputWidth = out_w_;
        desc.OutputHeight = out_h_;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(video_dev_->CreateVideoProcessorEnumerator(&desc, &direct_vp_nv12_enum_)) || !direct_vp_nv12_enum_) {
            return false;
        }
        UINT in_sup = 0;
        UINT out_sup = 0;
        if (FAILED(direct_vp_nv12_enum_->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &in_sup)) ||
            (in_sup & static_cast<UINT>(D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) == 0u ||
            FAILED(direct_vp_nv12_enum_->CheckVideoProcessorFormat(DXGI_FORMAT_NV12, &out_sup)) ||
            (out_sup & static_cast<UINT>(D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) == 0u) {
            direct_vp_nv12_enum_.reset();
            return false;
        }
        if (FAILED(video_dev_->CreateVideoProcessor(direct_vp_nv12_enum_.get(), 0, &direct_vp_nv12_)) || !direct_vp_nv12_) {
            direct_vp_nv12_enum_.reset();
            return false;
        }

        video_ctx_->VideoProcessorSetStreamAutoProcessingMode(direct_vp_nv12_.get(), 0, FALSE);
        const RECT src_rect{
            .left = static_cast<LONG>(st.src_x),
            .top = static_cast<LONG>(st.src_y),
            .right = static_cast<LONG>(st.src_x + st.copy_w),
            .bottom = static_cast<LONG>(st.src_y + st.copy_h),
        };
        const RECT dst_rect{
            .left = 0,
            .top = 0,
            .right = static_cast<LONG>(out_w_),
            .bottom = static_cast<LONG>(out_h_),
        };
        video_ctx_->VideoProcessorSetStreamSourceRect(direct_vp_nv12_.get(), 0, TRUE, &src_rect);
        video_ctx_->VideoProcessorSetStreamDestRect(direct_vp_nv12_.get(), 0, TRUE, &dst_rect);
        video_ctx_->VideoProcessorSetOutputTargetRect(direct_vp_nv12_.get(), TRUE, &dst_rect);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.Usage = 0;
        in_cs.RGB_Range = 0;
        in_cs.YCbCr_Matrix = 1;
        in_cs.YCbCr_xvYCC = 0;
        in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        video_ctx_->VideoProcessorSetStreamColorSpace(direct_vp_nv12_.get(), 0, &in_cs);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.Usage = 0;
        out_cs.RGB_Range = 0;
        out_cs.YCbCr_Matrix = 1;
        out_cs.YCbCr_xvYCC = 0;
        out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
        video_ctx_->VideoProcessorSetOutputColorSpace(direct_vp_nv12_.get(), &out_cs);

        direct_vp_in_w_ = in_w;
        direct_vp_in_h_ = in_h;
        return true;
    }

    bool direct_nv12_blt_to_slot(ID3D11Texture2D* wgc_tex, ABI::Windows::Graphics::SizeInt32 content_sz,
                                 const MonitorStream& st, Nv12Slot& slot) noexcept {
        if (!wgc_tex || !video_dev_ || !video_ctx_ || !slot.tex || !slot.out_view) return false;

        D3D11_TEXTURE2D_DESC td{};
        wgc_tex->GetDesc(&td);
        const UINT avail_w = (content_sz.Width > 0) ? std::min<UINT>(td.Width, static_cast<UINT>(content_sz.Width)) : td.Width;
        const UINT avail_h = (content_sz.Height > 0) ? std::min<UINT>(td.Height, static_cast<UINT>(content_sz.Height)) : td.Height;
        if (st.src_x + st.copy_w > avail_w || st.src_y + st.copy_h > avail_h) return false;

        const bool exact_full_match = (td.Width == src_w_ && td.Height == src_h_ && st.src_x == 0u && st.src_y == 0u);
        ID3D11VideoProcessorEnumerator* use_enum = vp_nv12_enum_.get();
        ID3D11VideoProcessor* use_vp = vp_nv12_.get();
        ID3D11VideoProcessorOutputView* use_out = slot.out_view.get();

        if (!exact_full_match) {
            if (!ensure_direct_nv12_processor(td.Width, td.Height, st)) {
                direct_nv12_disabled_ = true;
                return false;
            }
            if (!slot.direct_out_view) {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                const ULONG before = current_ref_count(slot.tex.get());
                if (FAILED(video_dev_->CreateVideoProcessorOutputView(
                        slot.tex.get(), direct_vp_nv12_enum_.get(), &ovd, &slot.direct_out_view)) ||
                    !slot.direct_out_view) {
                    direct_nv12_disabled_ = true;
                    return false;
                }
                const ULONG after = current_ref_count(slot.tex.get());
                if (after > before) slot.idle_refs += (after - before);
            }
            use_enum = direct_vp_nv12_enum_.get();
            use_vp = direct_vp_nv12_.get();
            use_out = slot.direct_out_view.get();
        }

        ID3D11VideoProcessorInputView* in_view =
            get_or_create_direct_in_view(wgc_tex, use_enum, td.Width, td.Height, st.session.pool_generation());
        if (!in_view) {
            direct_nv12_disabled_ = true;
            return false;
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in_view;
        if (FAILED(video_ctx_->VideoProcessorBlt(use_vp, use_out, 0, 1, &stream))) {
            direct_nv12_disabled_ = true;
            return false;
        }
        return true;
    }

    bool direct_nv12_blt_to_cpu_target(ID3D11Texture2D* wgc_tex, ABI::Windows::Graphics::SizeInt32 content_sz,
                                       const MonitorStream& st) noexcept {
        if (!wgc_tex || !video_dev_ || !video_ctx_ || !cpu_nv12_tex_ || !vp_cpu_nv12_out_view_) return false;

        D3D11_TEXTURE2D_DESC td{};
        wgc_tex->GetDesc(&td);
        const UINT avail_w = (content_sz.Width > 0) ? std::min<UINT>(td.Width, static_cast<UINT>(content_sz.Width)) : td.Width;
        const UINT avail_h = (content_sz.Height > 0) ? std::min<UINT>(td.Height, static_cast<UINT>(content_sz.Height)) : td.Height;
        if (st.src_x + st.copy_w > avail_w || st.src_y + st.copy_h > avail_h) return false;

        const bool exact_full_match = (td.Width == src_w_ && td.Height == src_h_ && st.src_x == 0u && st.src_y == 0u);
        ID3D11VideoProcessorEnumerator* use_enum = vp_nv12_enum_.get();
        ID3D11VideoProcessor* use_vp = vp_nv12_.get();
        ID3D11VideoProcessorOutputView* use_out = vp_cpu_nv12_out_view_.get();

        if (!exact_full_match) {
            if (!ensure_direct_nv12_processor(td.Width, td.Height, st)) {
                direct_nv12_disabled_ = true;
                return false;
            }
            if (!vp_direct_cpu_nv12_out_view_) {
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                if (FAILED(video_dev_->CreateVideoProcessorOutputView(
                        cpu_nv12_tex_.get(), direct_vp_nv12_enum_.get(), &ovd, &vp_direct_cpu_nv12_out_view_)) ||
                    !vp_direct_cpu_nv12_out_view_) {
                    direct_nv12_disabled_ = true;
                    return false;
                }
            }
            use_enum = direct_vp_nv12_enum_.get();
            use_vp = direct_vp_nv12_.get();
            use_out = vp_direct_cpu_nv12_out_view_.get();
        }

        ID3D11VideoProcessorInputView* in_view =
            get_or_create_direct_in_view(wgc_tex, use_enum, td.Width, td.Height, st.session.pool_generation());
        if (!in_view) {
            direct_nv12_disabled_ = true;
            return false;
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = in_view;
        if (FAILED(video_ctx_->VideoProcessorBlt(use_vp, use_out, 0, 1, &stream))) {
            direct_nv12_disabled_ = true;
            return false;
        }
        return true;
    }

    bool submit_cpu_nv12_from_src(uint8_t slot_idx) noexcept {
        if (slot_idx >= staging_nv12_tex_.size() || !vp_nv12_ || !video_ctx_ ||
            !ensure_vp_nv12_in_view() ||
            !vp_cpu_nv12_out_view_ || !cpu_nv12_tex_ || !staging_nv12_tex_[slot_idx]) {
            return false;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vp_nv12_in_view_.get();
        if (FAILED(video_ctx_->VideoProcessorBlt(vp_nv12_.get(), vp_cpu_nv12_out_view_.get(), 0, 1, &stream))) {
            return false;
        }
        dev_.ctx->CopyResource(staging_nv12_tex_[slot_idx].get(), cpu_nv12_tex_.get());
        dev_.ctx->Flush();
        return true;
    }

    bool update_and_submit_cpu_nv12(uint8_t slot_idx, bool& surface_dirty, bool allow_direct,
                                    bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (slot_idx >= staging_nv12_tex_.size() || !staging_nv12_tex_[slot_idx]) return false;

        if (allow_direct && !direct_nv12_disabled_ && single_monitor_full_cover_ &&
            streams_.size() == 1u && cpu_nv12_tex_) {
            bool direct_submitted = false;
            MonitorStream& st = *streams_[0];
            (void)st.session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
                if (out_got_new_frame) *out_got_new_frame = true;
                if (direct_nv12_blt_to_cpu_target(tex, content_sz, st)) {
                    dev_.ctx->CopyResource(staging_nv12_tex_[slot_idx].get(), cpu_nv12_tex_.get());
                    dev_.ctx->Flush();
                    src_tex_valid_ = false;
                    surface_dirty = false;
                    direct_submitted = true;
                    return;
                }
                if (ensure_src_tex()) {
                    wgc_detail::gpu_copy_clamped(dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                                 st.dst_x, st.dst_y, tex, content_sz,
                                                 st.src_x, st.src_y, st.copy_w, st.copy_h);
                    src_tex_valid_ = true;
                    surface_dirty = true;
                }
            });
            if (st.session.pool_generation() != direct_in_view_pool_gen_) {
                clear_direct_in_views();
            }
            if (direct_submitted) return true;
        } else if (update_from_monitors()) {
            if (out_got_new_frame) *out_got_new_frame = true;
            surface_dirty = true;
        }

        if (!surface_dirty || !src_tex_valid_) return false;
        if (!submit_cpu_nv12_from_src(slot_idx)) return false;
        surface_dirty = false;
        return true;
    }

    bool map_cpu_nv12_slot_into(uint8_t slot_idx, uint8_t* dst, size_t dst_size) noexcept {
        const size_t needed = frame_bytes_nv12();
        if (slot_idx >= staging_nv12_tex_.size() || !staging_nv12_tex_[slot_idx] ||
            !dst || needed == 0u || dst_size < needed) {
            return false;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dev_.ctx->Map(staging_nv12_tex_[slot_idx].get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(staging_nv12_tex_[slot_idx].get(), 0); });

        const auto row_bytes = static_cast<size_t>(out_w_);
        if (mapped.RowPitch < row_bytes) return false;
        const size_t total_rows = static_cast<size_t>(out_h_) + (static_cast<size_t>(out_h_) / 2u);
        const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
        if (mapped.RowPitch == row_bytes) {
            std::memcpy(dst, src_base, total_rows * row_bytes);
        } else {
            for (size_t y = 0; y < total_rows; ++y) {
                std::memcpy(dst + (y * row_bytes),
                            src_base + (y * mapped.RowPitch),
                            row_bytes);
            }
        }
        return true;
    }

    bool submit_cpu_bgra_from_src(uint8_t slot_idx,
                                  bool full_dirty = true,
                                  std::optional<RectI> dirty_rect = std::nullopt,
                                  bool* out_partial = nullptr,
                                  std::optional<RectI>* out_clamped_dirty = nullptr) noexcept {
        if (out_partial) *out_partial = false;
        if (out_clamped_dirty) *out_clamped_dirty = dirty_rect;
        if (slot_idx >= staging_tex_.size() || !staging_tex_[slot_idx] || !ensure_src_tex()) return false;
        ID3D11Texture2D* read_src = src_tex_.get();
        if (scaled_ && !staging_uses_cpu_scale_) {
            if (!vp_bgra_ || !video_ctx_ || !ensure_vp_bgra_in_view() || !vp_bgra_out_view_ || !scaled_bgra_tex_) {
                return false;
            }
            D3D11_VIDEO_PROCESSOR_STREAM stream{};
            stream.Enable = TRUE;
            stream.pInputSurface = vp_bgra_in_view_.get();
            if (FAILED(video_ctx_->VideoProcessorBlt(vp_bgra_.get(), vp_bgra_out_view_.get(), 0, 1, &stream))) {
                return false;
            }
            read_src = scaled_bgra_tex_.get();
        }
        bool partial_copy = false;
        if (!full_dirty && !staging_uses_cpu_scale_ && dirty_rect.has_value()) {
            const RectI r{
                .left = std::clamp(dirty_rect->left, 0, static_cast<int>(out_w_)),
                .top = std::clamp(dirty_rect->top, 0, static_cast<int>(out_h_)),
                .right = std::clamp(dirty_rect->right, 0, static_cast<int>(out_w_)),
                .bottom = std::clamp(dirty_rect->bottom, 0, static_cast<int>(out_h_)),
            };
            if (r.right > r.left && r.bottom > r.top &&
                (r.left > 0 || r.top > 0 ||
                 std::cmp_less(r.right, out_w_) || std::cmp_less(r.bottom, out_h_))) {
                const D3D11_BOX box{
                    .left = static_cast<UINT>(r.left),
                    .top = static_cast<UINT>(r.top),
                    .front = 0,
                    .right = static_cast<UINT>(r.right),
                    .bottom = static_cast<UINT>(r.bottom),
                    .back = 1,
                };
                dev_.ctx->CopySubresourceRegion(staging_tex_[slot_idx].get(), 0, 0, 0, 0, read_src, 0, &box);
                partial_copy = true;
                if (out_clamped_dirty) *out_clamped_dirty = r;
            }
        }
        if (!partial_copy) {
            dev_.ctx->CopyResource(staging_tex_[slot_idx].get(), read_src);
        }
        if (out_partial) *out_partial = partial_copy;
        dev_.ctx->Flush();
        return true;
    }

    bool update_and_submit_cpu_bgra(uint8_t slot_idx, bool& surface_dirty, bool allow_direct,
                                    bool* out_got_new_frame = nullptr) noexcept {
        if (out_got_new_frame) *out_got_new_frame = false;
        if (slot_idx >= staging_tex_.size() || !staging_tex_[slot_idx]) return false;

        if (allow_direct && !scaled_ && single_monitor_full_cover_ && streams_.size() == 1u) {
            bool direct_submitted = false;
            MonitorStream& st = *streams_[0];
            (void)st.session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
                if (out_got_new_frame) *out_got_new_frame = true;
                D3D11_TEXTURE2D_DESC td{};
                tex->GetDesc(&td);
                const UINT avail_w = (content_sz.Width > 0) ? std::min<UINT>(td.Width, static_cast<UINT>(content_sz.Width)) : td.Width;
                const UINT avail_h = (content_sz.Height > 0) ? std::min<UINT>(td.Height, static_cast<UINT>(content_sz.Height)) : td.Height;
                if (st.src_x + st.copy_w <= avail_w && st.src_y + st.copy_h <= avail_h) {
                    const D3D11_BOX box{
                        .left = st.src_x,
                        .top = st.src_y,
                        .front = 0,
                        .right = st.src_x + st.copy_w,
                        .bottom = st.src_y + st.copy_h,
                        .back = 1,
                    };
                    dev_.ctx->CopySubresourceRegion(staging_tex_[slot_idx].get(), 0, 0, 0, 0, tex, 0, &box);
                    dev_.ctx->Flush();
                    src_tex_valid_ = false;
                    surface_dirty = false;
                    direct_submitted = true;
                    return;
                }
                if (ensure_src_tex()) {
                    wgc_detail::gpu_copy_clamped(dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                                 st.dst_x, st.dst_y, tex, content_sz,
                                                 st.src_x, st.src_y, st.copy_w, st.copy_h);
                    src_tex_valid_ = true;
                    surface_dirty = true;
                }
            });
            if (direct_submitted) return true;
        } else if (update_from_monitors()) {
            if (out_got_new_frame) *out_got_new_frame = true;
            surface_dirty = true;
        }

        if (!surface_dirty || !src_tex_valid_) return false;
        if (!submit_cpu_bgra_from_src(slot_idx)) return false;
        surface_dirty = false;
        return true;
    }

    bool map_cpu_bgra_slot_into(uint8_t slot_idx, uint8_t* dst, uint32_t dst_stride,
                                const PendingBgraMeta& meta, bool pack_partial_crop,
                                bool& out_packed_crop) noexcept {
        out_packed_crop = false;
        const size_t row_bytes = static_cast<size_t>(out_w_) * 4u;
        if (slot_idx >= staging_tex_.size() || !staging_tex_[slot_idx] ||
            !dst || out_w_ == 0u || out_h_ == 0u || dst_stride < row_bytes) {
            return false;
        }
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dev_.ctx->Map(staging_tex_[slot_idx].get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(staging_tex_[slot_idx].get(), 0); });

        const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
        if (meta.partial_staging && !staging_uses_cpu_scale_ && meta.dirty_rect.has_value()) {
            const RectI& r = *meta.dirty_rect;
            const auto dw = static_cast<UINT>(r.right - r.left);
            const auto dh = static_cast<UINT>(r.bottom - r.top);
            const size_t copy_row_bytes = static_cast<size_t>(dw) * 4u;
            if (mapped.RowPitch < copy_row_bytes) return false;
            if (pack_partial_crop) {
                for (UINT y = 0; y < dh; ++y) {
                    std::memcpy(dst + (static_cast<size_t>(y) * copy_row_bytes),
                                src_base + (static_cast<size_t>(y) * mapped.RowPitch),
                                copy_row_bytes);
                }
                out_packed_crop = true;
            } else {
                for (UINT y = 0; y < dh; ++y) {
                    std::memcpy(dst + (static_cast<size_t>(r.top + static_cast<int>(y)) * dst_stride) +
                                    (static_cast<size_t>(r.left) * 4u),
                                src_base + (static_cast<size_t>(y) * mapped.RowPitch),
                                copy_row_bytes);
                }
            }
            return true;
        }
        if (staging_uses_cpu_scale_) {
            wgc_detail::cpu_scale_bgra_bilinear(src_base, src_w_, src_h_, mapped.RowPitch,
                                                dst, out_w_, out_h_, dst_stride);
        } else if (mapped.RowPitch == row_bytes && dst_stride == row_bytes) {
            std::memcpy(dst, src_base, frame_bytes());
        } else {
            for (UINT y = 0; y < out_h_; ++y) {
                std::memcpy(dst + (static_cast<size_t>(y) * dst_stride),
                            src_base + (static_cast<size_t>(y) * mapped.RowPitch),
                            row_bytes);
            }
        }
        return true;
    }

    bool create_video_processor(DXGI_FORMAT out_fmt,
                                wil::com_ptr<ID3D11VideoProcessorEnumerator>& out_enum,
                                wil::com_ptr<ID3D11VideoProcessor>& out_vp,
                                wil::com_ptr<ID3D11VideoProcessorInputView>& out_in_view,
                                bool is_yuv_output) noexcept {
        return create_video_processor_sized(out_w_, out_h_, out_fmt, out_enum, out_vp, out_in_view, is_yuv_output);
    }

    bool create_video_processor_sized(UINT dst_w, UINT dst_h, DXGI_FORMAT out_fmt,
                                      wil::com_ptr<ID3D11VideoProcessorEnumerator>& out_enum,
                                      wil::com_ptr<ID3D11VideoProcessor>& out_vp,
                                      wil::com_ptr<ID3D11VideoProcessorInputView>& out_in_view,
                                      bool is_yuv_output) noexcept {
        out_enum.reset();
        out_vp.reset();
        out_in_view.reset();

        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputWidth = src_w_;
        desc.InputHeight = src_h_;
        desc.OutputWidth = dst_w;
        desc.OutputHeight = dst_h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;

        if (FAILED(video_dev_->CreateVideoProcessorEnumerator(&desc, &out_enum)) || !out_enum) {
            return false;
        }
        UINT in_sup = 0;
        UINT out_sup = 0;
        if (FAILED(out_enum->CheckVideoProcessorFormat(DXGI_FORMAT_B8G8R8A8_UNORM, &in_sup)) ||
            (in_sup & static_cast<UINT>(D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_INPUT)) == 0u ||
            FAILED(out_enum->CheckVideoProcessorFormat(out_fmt, &out_sup)) ||
            (out_sup & static_cast<UINT>(D3D11_VIDEO_PROCESSOR_FORMAT_SUPPORT_OUTPUT)) == 0u) {
            out_enum.reset();
            return false;
        }

        if (FAILED(video_dev_->CreateVideoProcessor(out_enum.get(), 0, &out_vp)) || !out_vp) {
            out_enum.reset();
            return false;
        }

        if (src_tex_) {
            D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd{};
            ivd.FourCC = 0;
            ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
            ivd.Texture2D.MipSlice = 0;
            ivd.Texture2D.ArraySlice = 0;
            if (FAILED(video_dev_->CreateVideoProcessorInputView(src_tex_.get(), out_enum.get(), &ivd, &out_in_view)) || !out_in_view) {
                out_vp.reset();
                out_enum.reset();
                return false;
            }
        }

        // Disable automatic sharpening/denoise filters so crisp desktop text stays untouched.
        video_ctx_->VideoProcessorSetStreamAutoProcessingMode(out_vp.get(), 0, FALSE);

        const RECT src_rect{.left = 0, .top = 0, .right = static_cast<LONG>(src_w_), .bottom = static_cast<LONG>(src_h_)};
        const RECT dst_rect{.left = 0, .top = 0, .right = static_cast<LONG>(dst_w), .bottom = static_cast<LONG>(dst_h)};
        video_ctx_->VideoProcessorSetStreamSourceRect(out_vp.get(), 0, TRUE, &src_rect);
        video_ctx_->VideoProcessorSetStreamDestRect(out_vp.get(), 0, TRUE, &dst_rect);
        video_ctx_->VideoProcessorSetOutputTargetRect(out_vp.get(), TRUE, &dst_rect);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs{};
        in_cs.Usage = 0;
        in_cs.RGB_Range = 0;    // Full range sRGB 0..255
        in_cs.YCbCr_Matrix = 1; // BT.709
        in_cs.YCbCr_xvYCC = 0;
        in_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        video_ctx_->VideoProcessorSetStreamColorSpace(out_vp.get(), 0, &in_cs);

        D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs{};
        out_cs.Usage = 0;
        out_cs.RGB_Range = 0;
        out_cs.YCbCr_Matrix = 1; // BT.709
        out_cs.YCbCr_xvYCC = 0;
        out_cs.Nominal_Range = is_yuv_output
            ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235
            : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
        video_ctx_->VideoProcessorSetOutputColorSpace(out_vp.get(), &out_cs);
        return true;
    }

    bool add_nv12_pool_slot() noexcept {
        if (!vp_nv12_enum_ || !video_dev_) return false;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = out_w_;
        td.Height = out_h_;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_NV12;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET;

        Nv12Slot slot;
        if (FAILED(dev_.d3d->CreateTexture2D(&td, nullptr, &slot.tex)) || !slot.tex) return false;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
        ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        if (FAILED(video_dev_->CreateVideoProcessorOutputView(
                slot.tex.get(), vp_nv12_enum_.get(), &ovd, &slot.out_view)) || !slot.out_view) {
            return false;
        }
        slot.idle_refs = current_ref_count(slot.tex.get());
        try {
            nv12_pool_.push_back(std::move(slot));
        } catch (...) {
            return false;
        }
        return true;
    }

    template <typename ExternalFreeFn>
    std::optional<size_t> acquire_free_nv12_slot(ExternalFreeFn&& ext_free) {
        const size_t n = nv12_pool_.size();
        for (size_t attempt = 0; attempt < n; ++attempt) {
            const size_t idx = (nv12_cursor_ + attempt) % n;
            const Nv12Slot& s = nv12_pool_[idx];
            if (current_ref_count(s.tex.get()) <= s.idle_refs && ext_free(idx)) {
                nv12_cursor_ = (idx + 1u) % n;
                return idx;
            }
        }
        if (nv12_pool_.size() < 24u && add_nv12_pool_slot()) {
            nv12_cursor_ = 0;
            return nv12_pool_.size() - 1u;
        }
        return std::nullopt;
    }

    RECT region_{};
    uint32_t src_w_ = 0;
    uint32_t src_h_ = 0;
    uint32_t out_w_ = 0;
    uint32_t out_h_ = 0;
    bool scaled_ = false;
    bool staging_uses_cpu_scale_ = false;
    bool single_monitor_full_cover_ = false;
    bool direct_nv12_disabled_ = false;
    bool src_tex_valid_ = false;
    uint32_t primary_monitor_refresh_hz_ = 0u;

    wgc_detail::WgcDevice dev_;
    wil::com_ptr<ID3D11Texture2D> src_tex_;
    std::vector<std::unique_ptr<MonitorStream>> streams_;
    std::vector<RECT> dirty_scratch_;

    wil::com_ptr<ID3D11VideoDevice> video_dev_;
    wil::com_ptr<ID3D11VideoContext> video_ctx_;

    wil::com_ptr<ID3D11VideoProcessorEnumerator> vp_nv12_enum_;
    wil::com_ptr<ID3D11VideoProcessor> vp_nv12_;
    wil::com_ptr<ID3D11VideoProcessorInputView> vp_nv12_in_view_;
    wil::com_ptr<ID3D11VideoProcessorEnumerator> direct_vp_nv12_enum_;
    wil::com_ptr<ID3D11VideoProcessor> direct_vp_nv12_;
    UINT direct_vp_in_w_ = 0;
    UINT direct_vp_in_h_ = 0;
    std::vector<CachedDirectInView> direct_in_views_;
    uint64_t direct_in_view_pool_gen_ = 0;
    UINT direct_in_view_tex_w_ = 0;
    UINT direct_in_view_tex_h_ = 0;
    wil::com_ptr<ID3D11Texture2D> first_frame_nv12_staging_;
    std::vector<Nv12Slot> nv12_pool_;
    size_t nv12_cursor_ = 0;
    std::optional<size_t> last_nv12_idx_;

    wil::com_ptr<ID3D11Texture2D> cpu_nv12_tex_;
    wil::com_ptr<ID3D11VideoProcessorOutputView> vp_cpu_nv12_out_view_;
    wil::com_ptr<ID3D11VideoProcessorOutputView> vp_direct_cpu_nv12_out_view_;
    std::array<wil::com_ptr<ID3D11Texture2D>, 2> staging_nv12_tex_;
    std::optional<uint8_t> pending_nv12_slot_;
    uint8_t next_nv12_write_slot_ = 0u;

    wil::com_ptr<ID3D11VideoProcessorEnumerator> vp_bgra_enum_;
    wil::com_ptr<ID3D11VideoProcessor> vp_bgra_;
    wil::com_ptr<ID3D11VideoProcessorInputView> vp_bgra_in_view_;
    wil::com_ptr<ID3D11VideoProcessorOutputView> vp_bgra_out_view_;
    wil::com_ptr<ID3D11Texture2D> scaled_bgra_tex_;

    std::array<wil::com_ptr<ID3D11Texture2D>, 2> staging_tex_;
    std::array<PendingBgraMeta, 2> staging_bgra_meta_{};
    std::optional<uint8_t> pending_bgra_slot_;
    uint8_t next_bgra_write_slot_ = 0u;
};

} // namespace capusy
