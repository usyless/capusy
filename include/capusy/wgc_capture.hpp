#pragma once

#include "capture_logic.hpp"
#include "common.hpp"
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

    bool init(RECT region, std::span<const WgcMonitorRect> all_monitors,
              uint32_t src_w, uint32_t src_h, uint32_t out_w, uint32_t out_h,
              bool include_cursor, uint32_t target_fps, std::string& err) {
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

        // Composite source texture matching the exact selected virtual-screen region.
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
            err = "Failed to create WGC composite source texture";
            return false;
        }

        // Clear dead-space pixels to opaque black once.
        wil::com_ptr<ID3D11RenderTargetView> rtv;
        if (SUCCEEDED(dev_.d3d->CreateRenderTargetView(src_tex_.get(), nullptr, &rtv)) && rtv) {
            constexpr std::array<float, 4> black = {0.0f, 0.0f, 0.0f, 1.0f};
            dev_.ctx->ClearRenderTargetView(rtv.get(), black.data());
        }

        // On Win11 24H2+, avoid waking DWM 240x/sec when recording at low FPS (e.g. 15-30 FPS).
        const int64_t min_interval_100ns = (target_fps > 0 && target_fps <= 30u)
            ? (10'000'000ll / static_cast<int64_t>(target_fps * 2u))
            : 0ll;

        for (const WgcMonitorRect& m : all_monitors) {
            if (!m.hmon) continue;
            const RECT isect{
                .left = std::max(region_.left, m.rect.left),
                .top = std::max(region_.top, m.rect.top),
                .right = std::min(region_.right, m.rect.right),
                .bottom = std::min(region_.bottom, m.rect.bottom),
            };
            if (isect.right <= isect.left || isect.bottom <= isect.top) continue;

            auto st = std::make_unique<MonitorStream>();
            st->src_x = static_cast<UINT>(isect.left - m.rect.left);
            st->src_y = static_cast<UINT>(isect.top - m.rect.top);
            st->dst_x = static_cast<UINT>(isect.left - region_.left);
            st->dst_y = static_cast<UINT>(isect.top - region_.top);
            st->copy_w = static_cast<UINT>(isect.right - isect.left);
            st->copy_h = static_cast<UINT>(isect.bottom - isect.top);

            if (st->session.start(dev_.winrt_dev.get(), m.hmon, include_cursor, 2, min_interval_100ns)) {
                streams_.push_back(std::move(st));
            }
        }

        if (streams_.empty()) {
            err = "Failed to start Windows.Graphics.Capture session for recording region";
            shutdown();
            return false;
        }
        return true;
    }

    void shutdown() noexcept {
        for (const auto& st : streams_) st->session.stop();
        streams_.clear();
        nv12_pool_.clear();
        nv12_cursor_ = 0;
        last_nv12_idx_.reset();
        staging_nv12_tex_.reset();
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
        staging_tex_.reset();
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

    /// Waits briefly for each intersecting monitor to deliver its initial desktop frame so frame 0 is never black.
    void wait_initial_frames(const std::atomic<bool>& stop_requested, DWORD timeout_ms = 600u) {
        const ULONGLONG deadline = GetTickCount64() + timeout_ms;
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

    /// Initializes the single-pass GPU BGRA -> NV12 + scaling VideoProcessor pipeline for zero-copy HW MF encoding.
    bool init_nv12_pipeline() {
        if (!nv12_pool_.empty() && vp_nv12_) return true;
        if (!ensure_nv12_processor()) return false;

        // Pre-allocate a small ring of NV12 textures so steady-state recording has zero GPU allocations.
        nv12_pool_.clear();
        nv12_cursor_ = 0;
        last_nv12_idx_.reset();
        nv12_pool_.reserve(8);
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
        nv12_pool_.clear();
        nv12_cursor_ = 0;
        last_nv12_idx_.reset();
        if (!staging_nv12_tex_) {
            vp_nv12_.reset();
            vp_nv12_enum_.reset();
            vp_nv12_in_view_.reset();
        }
    }

    /// Runs GPU BGRA -> NV12 (plus scaling if `scale_pct < 100`) and returns a free pooled `ID3D11Texture2D`.
    /// When `changed == false` and a previous NV12 frame exists, reuses the last pooled NV12 texture directly
    /// with zero GPU work once released by the encoder, or falls back to a VRAM `CopyResource` (skipping VideoProcessorBlt).
    /// Returns `nullptr` if all pooled textures are currently held by the hardware encoder (never overwrites in-use frames).
    [[nodiscard]] wil::com_ptr<ID3D11Texture2D> render_nv12_frame(bool changed = true) {
        if (!vp_nv12_ || !video_ctx_ || !vp_nv12_in_view_ || nv12_pool_.empty()) return nullptr;

        if (!changed && last_nv12_idx_.has_value() && *last_nv12_idx_ < nv12_pool_.size()) {
            const Nv12Slot& prev = nv12_pool_[*last_nv12_idx_];
            if (prev.tex && current_ref_count(prev.tex.get()) <= prev.idle_refs) {
                return prev.tex;
            }
            if (prev.tex && dev_.ctx) {
                const wil::com_ptr<ID3D11Texture2D> prev_tex = prev.tex;
                const auto dst_idx = acquire_free_nv12_slot();
                if (!dst_idx) return nullptr;
                const Nv12Slot& dst = nv12_pool_[*dst_idx];
                dev_.ctx->CopyResource(dst.tex.get(), prev_tex.get());
                dev_.ctx->Flush();
                last_nv12_idx_ = *dst_idx;
                return dst.tex;
            }
        }

        const auto slot_idx = acquire_free_nv12_slot();
        if (!slot_idx) return nullptr;
        const Nv12Slot& slot = nv12_pool_[*slot_idx];

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vp_nv12_in_view_.get();

        if (FAILED(video_ctx_->VideoProcessorBlt(vp_nv12_.get(), slot.out_view.get(), 0, 1, &stream))) {
            return nullptr;
        }
        // Kick off GPU work immediately so the async MF encoder thread sees the completed NV12 surface without delay.
        if (dev_.ctx) dev_.ctx->Flush();
        last_nv12_idx_ = *slot_idx;
        return slot.tex;
    }

    /// Initializes the single-target GPU BGRA -> NV12 + NV12 staging readback pipeline for SW / WMV MF encoding.
    /// Cuts PCIe readback bandwidth, memcpy volume, and buffer pool RAM by 62.5% compared to 32bpp RGB32.
    bool init_cpu_nv12_pipeline() {
        if (staging_nv12_tex_ && cpu_nv12_tex_ && vp_cpu_nv12_out_view_ && vp_nv12_) return true;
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
        if (FAILED(dev_.d3d->CreateTexture2D(&sd, nullptr, &staging_nv12_tex_)) || !staging_nv12_tex_) {
            release_cpu_nv12_pipeline();
            return false;
        }
        return true;
    }

    void release_cpu_nv12_pipeline() noexcept {
        staging_nv12_tex_.reset();
        vp_cpu_nv12_out_view_.reset();
        cpu_nv12_tex_.reset();
        if (nv12_pool_.empty()) {
            vp_nv12_.reset();
            vp_nv12_enum_.reset();
            vp_nv12_in_view_.reset();
        }
    }

    /// Runs GPU BGRA -> NV12 (plus scaling if `scaled_`) and copies tightly packed NV12
    /// (Y plane followed immediately by interleaved UV plane, row stride `out_w_`) into `dst`.
    bool readback_cpu_nv12_into(uint8_t* dst, size_t dst_size) noexcept {
        const size_t needed = frame_bytes_nv12();
        if (!vp_nv12_ || !video_ctx_ || !vp_nv12_in_view_ || !vp_cpu_nv12_out_view_ ||
            !cpu_nv12_tex_ || !staging_nv12_tex_ || !dst || needed == 0u || dst_size < needed) {
            return false;
        }

        D3D11_VIDEO_PROCESSOR_STREAM stream{};
        stream.Enable = TRUE;
        stream.pInputSurface = vp_nv12_in_view_.get();
        if (FAILED(video_ctx_->VideoProcessorBlt(vp_nv12_.get(), vp_cpu_nv12_out_view_.get(), 0, 1, &stream))) {
            return false;
        }

        dev_.ctx->CopyResource(staging_nv12_tex_.get(), cpu_nv12_tex_.get());
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dev_.ctx->Map(staging_nv12_tex_.get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(staging_nv12_tex_.get(), 0); });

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

    /// Ensures CPU BGRA staging pipeline is ready (uses GPU VideoProcessor scaling when `scaled_`, with CPU fallback).
    bool init_cpu_pipeline(std::string& err) {
        if (staging_tex_) return true;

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
        if (FAILED(dev_.d3d->CreateTexture2D(&sd, nullptr, &staging_tex_)) || !staging_tex_) {
            err = "Failed to create D3D11 staging texture";
            return false;
        }
        staging_uses_cpu_scale_ = scaled_ && !gpu_scaled;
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

    /// Reads the current composed GPU frame directly into `dst` (32bpp top-down BGRA, `out_w × out_h`,
    /// row pitch `dst_stride >= out_w * 4`), avoiding intermediate full-frame scratch buffers.
    bool readback_cpu_bgra_into(uint8_t* dst, uint32_t dst_stride) noexcept {
        const size_t row_bytes = static_cast<size_t>(out_w_) * 4u;
        if (!staging_tex_ || !dst || out_w_ == 0u || out_h_ == 0u || dst_stride < row_bytes) return false;

        ID3D11Texture2D* read_src = src_tex_.get();
        if (scaled_ && !staging_uses_cpu_scale_) {
            if (!vp_bgra_ || !video_ctx_ || !vp_bgra_in_view_ || !vp_bgra_out_view_ || !scaled_bgra_tex_) {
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

        dev_.ctx->CopyResource(staging_tex_.get(), read_src);
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(dev_.ctx->Map(staging_tex_.get(), 0, D3D11_MAP_READ, 0, &mapped)) || !mapped.pData) {
            return false;
        }
        const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(staging_tex_.get(), 0); });

        const auto* src_base = static_cast<const uint8_t*>(mapped.pData);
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

    /// Captures a one-shot downsampled `ui::Raster` thumbnail (`max(w, h) <= max_side`, opaque BGRA)
    /// from the current GPU frame without keeping a permanent staging buffer or full-resolution raster.
    /// Scales down on the GPU first via `ID3D11VideoProcessor` when available (< 1 MiB staging readback).
    [[nodiscard]] std::optional<ui::Raster> copy_first_frame(uint32_t max_side = FIRST_FRAME_MAX_SIDE) {
        if (!dev_.d3d || !dev_.ctx || !src_tex_ || src_w_ == 0u || src_h_ == 0u || out_w_ == 0u || out_h_ == 0u) {
            return std::nullopt;
        }

        const auto [tw, th] = ui::fit_scaled_size(out_w_, out_h_, max_side);
        if (tw == 0u || th == 0u) return std::nullopt;

        if ((src_w_ != tw || src_h_ != th) && ensure_video_interfaces()) {
            wil::com_ptr<ID3D11VideoProcessorEnumerator> vp_enum;
            wil::com_ptr<ID3D11VideoProcessor> vp;
            wil::com_ptr<ID3D11VideoProcessorInputView> in_view;
            if (create_video_processor_sized(tw, th, DXGI_FORMAT_B8G8R8A8_UNORM, vp_enum, vp, in_view, false)) {
                D3D11_TEXTURE2D_DESC td{};
                td.Width = tw;
                td.Height = th;
                td.MipLevels = 1;
                td.ArraySize = 1;
                td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                td.SampleDesc.Count = 1;
                td.Usage = D3D11_USAGE_DEFAULT;
                td.BindFlags = D3D11_BIND_RENDER_TARGET;
                wil::com_ptr<ID3D11Texture2D> thumb_gpu;
                wil::com_ptr<ID3D11VideoProcessorOutputView> out_view;
                D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd{};
                ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
                if (SUCCEEDED(dev_.d3d->CreateTexture2D(&td, nullptr, &thumb_gpu)) && thumb_gpu &&
                    SUCCEEDED(video_dev_->CreateVideoProcessorOutputView(thumb_gpu.get(), vp_enum.get(), &ovd, &out_view)) &&
                    out_view) {
                    D3D11_VIDEO_PROCESSOR_STREAM stream{};
                    stream.Enable = TRUE;
                    stream.pInputSurface = in_view.get();
                    if (SUCCEEDED(video_ctx_->VideoProcessorBlt(vp.get(), out_view.get(), 0, 1, &stream))) {
                        D3D11_TEXTURE2D_DESC sd{};
                        sd.Width = tw;
                        sd.Height = th;
                        sd.MipLevels = 1;
                        sd.ArraySize = 1;
                        sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
                        sd.SampleDesc.Count = 1;
                        sd.Usage = D3D11_USAGE_STAGING;
                        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                        wil::com_ptr<ID3D11Texture2D> thumb_stg;
                        if (SUCCEEDED(dev_.d3d->CreateTexture2D(&sd, nullptr, &thumb_stg)) && thumb_stg) {
                            dev_.ctx->CopyResource(thumb_stg.get(), thumb_gpu.get());
                            D3D11_MAPPED_SUBRESOURCE mapped{};
                            if (SUCCEEDED(dev_.ctx->Map(thumb_stg.get(), 0, D3D11_MAP_READ, 0, &mapped)) && mapped.pData) {
                                const auto unmap_guard = wil::scope_exit([&] { dev_.ctx->Unmap(thumb_stg.get(), 0); });
                                return make_thumbnail_from_bgra(
                                    static_cast<const uint8_t*>(mapped.pData), tw, th, mapped.RowPitch,
                                    tw, th, max_side);
                            }
                        }
                    }
                }
            }
        }

        // Fallback when GPU VideoProcessor is unavailable (e.g., WARP) or source already fits within max_side.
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
        bool has_first_frame = false;
    };

    struct Nv12Slot {
        wil::com_ptr<ID3D11Texture2D> tex;
        wil::com_ptr<ID3D11VideoProcessorOutputView> out_view;
        ULONG idle_refs = 2;
    };

    static ULONG current_ref_count(IUnknown* p) noexcept {
        if (!p) return 0;
        p->AddRef();
        return p->Release();
    }

    bool drain_stream(MonitorStream& st) noexcept {
        return st.session.consume_latest_frame([&](ID3D11Texture2D* tex, ABI::Windows::Graphics::SizeInt32 content_sz) noexcept {
            wgc_detail::gpu_copy_clamped(dev_.ctx.get(), src_tex_.get(), src_w_, src_h_,
                                         st.dst_x, st.dst_y, tex, content_sz,
                                         st.src_x, st.src_y, st.copy_w, st.copy_h);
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
        if (vp_nv12_ && vp_nv12_enum_ && vp_nv12_in_view_) return true;
        if (!ensure_video_interfaces()) return false;
        return create_video_processor(DXGI_FORMAT_NV12, vp_nv12_enum_, vp_nv12_, vp_nv12_in_view_, true);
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

    bool add_nv12_pool_slot() {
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
        nv12_pool_.push_back(std::move(slot));
        return true;
    }

    std::optional<size_t> acquire_free_nv12_slot() {
        const size_t n = nv12_pool_.size();
        for (size_t attempt = 0; attempt < n; ++attempt) {
            const size_t idx = (nv12_cursor_ + attempt) % n;
            const Nv12Slot& s = nv12_pool_[idx];
            if (current_ref_count(s.tex.get()) <= s.idle_refs) {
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

    wgc_detail::WgcDevice dev_;
    wil::com_ptr<ID3D11Texture2D> src_tex_;
    std::vector<std::unique_ptr<MonitorStream>> streams_;

    wil::com_ptr<ID3D11VideoDevice> video_dev_;
    wil::com_ptr<ID3D11VideoContext> video_ctx_;

    wil::com_ptr<ID3D11VideoProcessorEnumerator> vp_nv12_enum_;
    wil::com_ptr<ID3D11VideoProcessor> vp_nv12_;
    wil::com_ptr<ID3D11VideoProcessorInputView> vp_nv12_in_view_;
    std::vector<Nv12Slot> nv12_pool_;
    size_t nv12_cursor_ = 0;
    std::optional<size_t> last_nv12_idx_;

    wil::com_ptr<ID3D11Texture2D> cpu_nv12_tex_;
    wil::com_ptr<ID3D11VideoProcessorOutputView> vp_cpu_nv12_out_view_;
    wil::com_ptr<ID3D11Texture2D> staging_nv12_tex_;

    wil::com_ptr<ID3D11VideoProcessorEnumerator> vp_bgra_enum_;
    wil::com_ptr<ID3D11VideoProcessor> vp_bgra_;
    wil::com_ptr<ID3D11VideoProcessorInputView> vp_bgra_in_view_;
    wil::com_ptr<ID3D11VideoProcessorOutputView> vp_bgra_out_view_;
    wil::com_ptr<ID3D11Texture2D> scaled_bgra_tex_;

    wil::com_ptr<ID3D11Texture2D> staging_tex_;
};

} // namespace capusy
