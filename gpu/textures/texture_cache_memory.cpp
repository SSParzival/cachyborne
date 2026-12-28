// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// The texture cache: write-backs of GPU-written images and the collector that evicts images
// and samplers when memory runs short.
#include "textures/texture_cache.h"
#include "shim/bb_env.h"
#include "textures/image_spares.h"
#include "textures/image_download.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <numeric>

#include "bbport_free_check.h"
#include "bbport_guest_memory.h"
#include "common/scope_exit.h"
#include "core/memory.h"
#include "buffers/buffer_cache.h"
#include "vulkan/instance.h"
#include "render/runtime.h"
#include "render/scheduler.h"

namespace VideoCore {

namespace {

constexpr u64 MiB = 1ull << 20;
constexpr u64 GiB = 1ull << 30;
/// Without a budget from the driver.
constexpr u64 DefaultPressureMemory = GiB + 512 * MiB;
constexpr u64 DefaultCriticalMemory = 3 * GiB;
/// The usage the marks are placed under (cards with more memory keep the rest for it).
constexpr s64 TargetThreshold = 8 * GiB;

u64 SteadySeconds() {
    return u64(std::chrono::duration_cast<std::chrono::seconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
}

} // namespace

u64 TextureCache::GuestImageHash(const Image& image) {
    // ReadBacking bypasses GPU read traps and handles unmapped guest holes. Streaming avoids
    // retaining an image-sized host allocation on machines with 16 GB of system memory.
    return image.GuestMemoryHash();
}

bool TextureCache::GuestMemoryReused(const Image& image) {
    // Unknown ownership fails closed: never restore an old image over a new guest allocation.
    return !image.gpu_base_valid || GuestImageHash(image) != image.gpu_base_hash;
}

void TextureCache::UpdateMemoryBudget(u64 budget) {
    if (!instance.CanReportMemoryUsage()) {
        trigger_gc_memory = 0;
        pressure_gc_memory = DefaultPressureMemory;
        critical_gc_memory = DefaultCriticalMemory;
        return;
    }
    const s64 local = s64(budget != 0 ? budget : instance.GetTotalMemoryBudget());
    const s64 threshold = std::min<s64>(local, TargetThreshold);
    // Pressure: 60 % of the threshold free, but on cards under 16 GB 30 % of the budget (at least
    // 2 GB): 60 % of an 8 GB card's budget had the collector evicting hundreds of images every
    // 5 s at 3 GB used (#204). Critical: 20 % of the threshold (at least 512 MB).
    const s64 pressure_free = std::min(threshold * 6 / 10, std::max(local * 3 / 10, s64(2 * GiB)));
    pressure_gc_memory = std::max<u64>(
        std::min(local - pressure_free, local - s64(GiB)), DefaultPressureMemory);
    critical_gc_memory = std::max<u64>(
        std::min(local - threshold * 2 / 10, local - s64(512 * MiB)), DefaultCriticalMemory);
    // Small cards: the floors above (1.5 and 3 GB) are past a 2 GB card's whole budget, so the
    // collector never turned aggressive and the driver paged VRAM out (GTX 1050 laptop: 1926 MiB
    // used of 1977, "critical 3072"). The marks stay under 80 % and 90 % of the budget (which
    // already leaves the system an eighth of the driver's): 70 % and 85 % held a 2 GB card at
    // ~1.1 GB with its textures evicted all the time. BB_GC_SMALL_MARKS=P,C (percent).
    static const std::pair<u64, u64> caps = [] {
        unsigned long long p = 80, c = 90;
        if (const char* v = bb_env("BB_GC_SMALL_MARKS")) {
            std::sscanf(v, "%llu,%llu", &p, &c);
        }
        return std::pair<u64, u64>{std::min<u64>(p, 95), std::min<u64>(c, 97)};
    }();
    pressure_gc_memory = std::min<u64>(pressure_gc_memory, u64(local) / 100 * caps.first);
    critical_gc_memory = std::min<u64>(critical_gc_memory, u64(local) / 100 * caps.second);
    // The collector runs at any usage: below the pressure mark it only evicts images unused for
    // BB_GC_IDLE_SECONDS (an area left behind). It used to start at (budget - 8 GB) / 2 (4 GB on
    // a 16 GB card): such images stayed. BB_GC_TRIGGER_MB=N: from N MiB on, as a test.
    static const u64 trigger_override = bb_env_int("BB_GC_TRIGGER_MB", ~0ull);
    trigger_gc_memory = trigger_override != ~0ull ? trigger_override << 20 : 0;
}

void TextureCache::ProcessDownloadImages() {
    // Every fence comes here (~450 a frame): the lock only when something is queued.
    if (!downloads_queued.load(std::memory_order_acquire)) {
        return;
    }
    std::scoped_lock lk{download_mutex};
    downloads_queued.store(false, std::memory_order_relaxed);
    for (const ImageId image_id : download_images) {
        DownloadImageMemory(image_id, true);
    }
    download_images.clear();
}

void TextureCache::DownloadImageMemory(ImageId image_id, bool sync, bool wait_in_place) {
    Image& image = slot_images[image_id];
    if (False(image.flags & ImageFlagBits::GpuModified)) {
        return;
    }
    const auto download_plane = [&](vk::ImageAspectFlagBits aspect) {
        auto planned = PlanImageDownload(image.info, aspect);
        if (!planned || !planned->guest_address) {
            return; // Never interpret tiled/MSAA bytes as a linear guest surface.
        }
        auto plan = std::move(*planned);
        static const bool store_unwatched = bb_env("BB_STORE_UNWATCHED") != nullptr &&
                                            bb_env("BB_STORE_UNWATCHED")[0] == '1';
        const bool watched_partial = !store_unwatched && image.IsTracked() &&
                                     (image.track_addr > plan.guest_address ||
                                      image.track_addr_end < plan.guest_address + plan.guest_size);
        const u64 watch_begin = watched_partial ? image.track_addr : 0;
        const u64 watch_end = watched_partial ? image.track_addr_end : ~u64{0};
        if (watched_partial && watch_begin >= watch_end) {
            return;
        }
        // Keep the in-place fast path and VRAM mirror in command-stream order only when the entire
        // guest span is still watched and every slice meets Vulkan buffer-offset alignment.
        const u64 alignment = std::lcm<u64>(4, ImageCopyBlockBytes(image.info.pixel_format, aspect));
        if (!watched_partial && plan.guest_address &&
            std::ranges::all_of(plan.slices, [&](const auto& slice) {
                return (plan.guest_address + slice.guest_offset) % alignment == 0;
            })) {
            const auto [arena, offset] =
                buffer_cache.ObtainBuffer(plan.guest_address, plan.guest_size, true);
            if (offset % alignment == plan.guest_address % alignment) {
                const auto copies = plan.Copies(offset, true);
                runtime.DownloadImage(&image, arena, copies);
                if (buffer_cache.IsInPlace(plan.guest_address, plan.guest_size)) {
                    // When evicting an image under VRAM pressure (wait_in_place), complete the
                    // GPU copy before FreeImage() untracks the guest pages so in-flight writes
                    // cannot land over newly reused guest memory or leave a partial write-back.
                    if (wait_in_place) {
                        scheduler.Finish();
                    }
                    return;
                }
            }
        }
        // Tight staging excludes guest row/slice padding, including small BC mip tails.
        const auto staging = runtime.GetStagingPool().Request(
            plan.staging_size, MemoryType::HostCached, std::lcm<u64>(256, alignment), !sync);
        const auto copies = plan.Copies(staging.offset, false);
        runtime.DownloadImage(&image, staging.buffer, copies);
        const auto write_back = [this, plan = std::move(plan), watch_begin,
                                 watch_end](const auto& download) {
            download.Invalidate();
            const auto emit = [this](u64 address, const u8* data, u64 row_bytes, u64 row_pitch,
                                     u64 rows) {
                if (BbFreeCheck::WatchEnabled()) {
                    for (u64 row = 0; row < rows; ++row) {
                        BbFreeCheck::Check(address + row * row_pitch, row_bytes,
                                           data + row * row_bytes, BbFreeCheck::ImageDownload);
                    }
                }
                if (Core::Memory::Instance()->TryWriteBackingRows(
                        address, data, row_bytes, row_pitch, rows)) {
                    buffer_cache.InvalidateMemory(address, (rows - 1) * row_pitch + row_bytes);
                }
            };
            plan.WriteRows(download.mapped, [watch_begin, watch_end, &emit](
                                                u64 address, const u8* data, u64 row_bytes,
                                                u64 row_pitch, u64 rows) {
                if (rows == 0 || row_bytes == 0) {
                    return;
                }
                const u64 span_end = address + (rows - 1) * row_pitch + row_bytes;
                if (address >= watch_begin && span_end <= watch_end) {
                    emit(address, data, row_bytes, row_pitch, rows);
                    return;
                }
                for (u64 row = 0; row < rows; ++row) {
                    const u64 row_addr = address + row * row_pitch;
                    const u64 lo = std::max(row_addr, watch_begin);
                    const u64 hi = std::min(row_addr + row_bytes, watch_end);
                    if (lo < hi) {
                        emit(lo, data + (lo - row_addr), hi - lo, row_pitch, 1);
                    }
                }
            });
        };
        if (sync) {
            scheduler.Finish();
            write_back(staging);
        } else {
            scheduler.DeferPriorityOperation([this, staging, write_back] {
                write_back(staging);
                runtime.GetStagingPool().FreeDeferred(staging);
            });
        }
    };
    download_plane(image.info.props.is_depth ? vk::ImageAspectFlagBits::eDepth
                                             : vk::ImageAspectFlagBits::eColor);
    if (image.info.props.has_stencil && image.info.stencil_addr) {
        download_plane(vk::ImageAspectFlagBits::eStencil);
    }
}

void TextureCache::NoteVramShort() {
    vram_short_until.store(SteadySeconds() + 30, std::memory_order_relaxed);
}

bool TextureCache::VramShort() {
    return SteadySeconds() < vram_short_until.load(std::memory_order_relaxed);
}

void TextureCache::RunGarbageCollector() {
    SCOPE_EXIT {
        ++gc_tick;
    };
    GarbageCollectImages();
    GarbageCollectSamplers();
}

void TextureCache::GarbageCollectImages() {
    // BB_GC_BUDGET_MB=N: so on any GPU with a fixed budget (tests).
    static const u64 forced_budget = bb_env_int("BB_GC_BUDGET_MB", 0) << 20;
    if (instance.CanReportMemoryUsage()) {
        total_used_memory = instance.GetDeviceMemoryUsage();
        // Integrated GPUs (Steam Deck): the usage covers system memory heaps holding much more
        // than images, over the startup budget: the marks follow the driver's current budget.
        if (instance.IsIntegrated() || forced_budget) {
            const u64 budget = forced_budget ? forced_budget : instance.GetDeviceMemoryBudgetNow();
            if (budget != 0) {
                trigger_gc_memory = budget / 10 * 7;
                pressure_gc_memory = budget / 100 * 85;
                critical_gc_memory = budget / 100 * 95;
            }
        }
    }
    BbStats::gc_used_bytes.store(total_used_memory, std::memory_order_relaxed);
    BbStats::gc_trigger_bytes.store(trigger_gc_memory, std::memory_order_relaxed);
    BbStats::gc_critical_bytes.store(critical_gc_memory, std::memory_order_relaxed);
    // The game's data has a share of VRAM of its own (BufferCache::LayerMirrorFloor, a quarter of
    // the budget): while its copies hold less, images make room, so the game's geometry is read
    // from VRAM and not over the bus (GTX 1050, 2 GB: the texture cache held the VRAM, 6-150 MiB of
    // copies, the G-buffer took 15 ms reading vertices over PCIe). At most half of each mark.
    u64 pressure_mark = pressure_gc_memory, critical_mark = critical_gc_memory;
    if (instance.CanReportMemoryUsage() && !instance.IsIntegrated() && BbGuestMemory::LayerMemory()) {
        const u64 budget = instance.GetTotalMemoryBudget();
        const u64 floor = VideoCore::BufferCache::LayerMirrorFloor(budget);
        const u64 mirrors = BbStats::residency_alloc_bytes.load(std::memory_order_relaxed);
        if (mirrors < floor &&
            BbStats::mirror_copies_waiting.load(std::memory_order_relaxed)) {
            const u64 lack =
                std::min(floor - mirrors, VideoCore::BufferCache::LayerMirrorHeadroom(budget));
            pressure_mark -= std::min(lack, pressure_mark / 2);
            critical_mark -= std::min(lack, critical_mark / 2);
        }
    }

    // Ages in seconds: gc_tick (a guest submission each, hundreds a second) at each of the last
    // 64 seconds. Once a second: near the driver's budget the collector evicts by submissions.
    const u64 second = SteadySeconds();
    if (second != gc_second) {
        gc_second = second;
        // Small discrete cards: the marks follow the driver's current budget (the startup one was
        // 1.57 GB on the 2 GB laptop, 1.75-1.83 GB later: textures were evicted at 1.1-1.3 GB,
        // 30-75 a second, while 0.4 GB stayed free; 2026-10-25). BB_GC_LIVE_BUDGET=0: startup one.
        static const bool live_budget = !bb_env_off("BB_GC_LIVE_BUDGET");
        if (live_budget && instance.CanReportMemoryUsage() && !instance.IsIntegrated() &&
            instance.GetTotalMemoryBudget() <= (u64{4} << 30)) {
            if (const u64 now_budget = instance.GetDeviceMemoryBudgetNow(); now_budget != 0) {
                UpdateMemoryBudget(now_budget);
                // With room for an area load on top (new mirrors and staging before the old ones go:
                // 300-400 MiB at once): 75 % and 85 % of the current budget, not 80 % and 90 %
                // (VRAM went to 2 GB of 1.75 on the laptop, the driver paging).
                pressure_gc_memory = std::min<u64>(pressure_gc_memory, now_budget / 100 * 75);
                critical_gc_memory = std::min<u64>(critical_gc_memory, now_budget / 100 * 85);
            }
        }
        // Freed images kept for reuse (HostImage::TrimRecycled): an eighth of the budget at most, a
        // sixteenth past the pressure mark, none past the critical one (they count in the usage).
        const u64 recycle_budget = instance.GetTotalMemoryBudget();
        HostImage::TrimRecycled(total_used_memory >= critical_mark   ? 0
                                : total_used_memory >= pressure_mark ? recycle_budget / 16
                                                                     : recycle_budget / 8);
        // Spare images made ahead (image_spares.h): their own cap, halved past the pressure mark.
        ImageSpares::Trim(total_used_memory >= critical_mark   ? 0
                          : total_used_memory >= pressure_mark ? recycle_budget / 64
                                                               : recycle_budget / 32);
        if (instance.CanReportMemoryUsage() && !instance.IsIntegrated()) {
            const u64 budget = instance.GetDeviceMemoryBudgetNow();
            if (budget != 0 && total_used_memory >= budget / 100 * 92 &&
                vram_short_until.load(std::memory_order_relaxed) < second + 2) {
                vram_short_until.store(second + 2, std::memory_order_relaxed);
            }
        }
        BbStats::coarse_second.store(u32(second), std::memory_order_relaxed);
        ReportPartialUploads();
        gc_tick_at_second[second % gc_tick_at_second.size()] = gc_tick;
    }
    if (BbToggle::Disabled(BbToggle::TextureCollector) || total_used_memory < trigger_gc_memory) {
        return;
    }
    static const bool idle_evict_always = bb_env_on("BB_VRAM_IDLE_ALWAYS");
    if (!idle_evict_always && !forced_budget && instance.CanReportMemoryUsage() &&
        total_used_memory < pressure_mark &&
        second >= vram_short_until.load(std::memory_order_relaxed) &&
        !BbStats::mirror_copies_waiting.load(std::memory_order_relaxed)) {
        return;
    }

    // Below the pressure mark an image goes once unused for BB_GC_IDLE_SECONDS (20): the
    // textures of an area left behind. Under pressure after BB_GC_PRESSURE_IDLE_SECONDS (5), over
    // the critical mark after 1 s, and only then by submissions (80/160 ticks): textures off
    // screen for a moment were evicted and uploaded again when the camera turned back, and the
    // frame rate fell the longer one played.
    static const u64 idle_seconds = std::clamp<u64>(bb_env_int("BB_GC_IDLE_SECONDS", 20), 1, 63);
    static const u64 pressure_idle_seconds =
        std::clamp<u64>(bb_env_int("BB_GC_PRESSURE_IDLE_SECONDS", 5), 0, 63);
    const auto tick_seconds_ago = [&](u64 seconds) {
        return gc_tick_at_second[(second - seconds) % gc_tick_at_second.size()];
    };
    const u64 idle_tick = tick_seconds_ago(idle_seconds);

    std::scoped_lock lock{mutex};
    bool pressured = false;
    bool aggressive = false;
    u64 below_tick = 0;
    size_t deletions = 0;
    u32 visited = 0;
    // `emergency`: over the critical mark after what was unused for a second went.
    const auto configure = [&](bool allow_aggressive, bool emergency = false) {
        pressured = total_used_memory >= pressure_mark;
        aggressive = allow_aggressive && total_used_memory >= critical_mark;
        below_tick = gc_tick - std::min<u64>(aggressive ? 160 : pressured ? 80 : 16, gc_tick);
        if (!pressured && !aggressive) {
            below_tick = std::min(below_tick, idle_tick);
        } else if (!emergency && second >= vram_short_until.load(std::memory_order_relaxed)) {
            below_tick =
                std::min(below_tick, tick_seconds_ago(aggressive ? 1 : pressure_idle_seconds));
        }
        deletions = aggressive ? 40 : pressured ? 20 : 10;
        visited = 0;
    };
    const auto evict = [&](ImageId image_id) {
        if (deletions == 0 || ++visited > 256) {
            return true;
        }
        Image& image = slot_images[image_id];
        // ayozetr df102802: a shared page write is only a suspicion. Settle it before
        // SafeToDownload treats the image as dirty and drops GPU-only effects.
        if (True(image.flags & ImageFlagBits::GpuModified) &&
            True(image.flags & ImageFlagBits::MaybeCpuDirty) &&
            False(image.flags & (ImageFlagBits::CpuDirty | ImageFlagBits::GpuDirty)) &&
            image.hash == GuestImageHash(image)) {
            image.flags &= ~ImageFlagBits::MaybeCpuDirty;
        }
        const bool write_back = image.SafeToDownload();
        // Images with layouts we cannot restore, or writable images below pressure, neither
        // use up the deletions nor stay first in line. Previously the oldest ten being
        // such targets stopped the collector for good.
        const bool keep = write_back && (!pressured ||
            !PlanImageDownload(image.info, image.info.props.is_depth
                                               ? vk::ImageAspectFlagBits::eDepth
                                               : vk::ImageAspectFlagBits::eColor).has_value() ||
             (image.info.props.has_stencil && image.info.stencil_addr &&
              !PlanImageDownload(image.info, vk::ImageAspectFlagBits::eStencil).has_value()));
        if (keep) {
            lru_cache.Touch(image.lru_id, gc_tick);
            BbStats::gc_kept_images.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        --deletions;
        if (write_back && !GuestMemoryReused(image)) {
            // Synchronously, while the image still watches its pages: a deferred write-back
            // (including Linux dma-buf in-place copies) must finish before FreeImage() releases
            // page tracking, or it can land over whatever the game stores there meanwhile.
            DownloadImageMemory(image_id, true, true);
            ++gc_downloads;
        }
        ++gc_evictions;
        BbStats::gc_freed_images.fetch_add(1, std::memory_order_relaxed);
        FreeImage(image_id);
        if (total_used_memory < critical_mark) {
            if (aggressive) {
                deletions >>= 2;
                aggressive = false;
                return false;
            }
            if (pressured && total_used_memory < pressure_mark) {
                deletions >>= 1;
                pressured = false;
            }
        }
        return false;
    };

    configure(false);
    lru_cache.ForEachItemBelow(below_tick, evict);
    if (total_used_memory >= critical_mark) {
        configure(true);
        lru_cache.ForEachItemBelow(below_tick, evict);
    }
    if (total_used_memory >= critical_mark) {
        // Still over it: what was used a moment ago goes too (out of memory otherwise).
        configure(true, true);
        lru_cache.ForEachItemBelow(below_tick, evict);
    }
    // Evictions under pressure, at most every 5 s.
    if (pressured || gc_downloads != 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now - gc_report_time >= std::chrono::seconds(5)) {
            std::printf("Texture cache: memory pressure, %llu of %llu MiB (critical %llu): "
                        "%llu images evicted, %llu written back since the last report\n",
                        (unsigned long long)(total_used_memory >> 20),
                        (unsigned long long)(pressure_mark >> 20),
                        (unsigned long long)(critical_mark >> 20),
                        (unsigned long long)gc_evictions, (unsigned long long)gc_downloads);
            gc_report_time = now;
            gc_evictions = gc_downloads = 0;
        }
    }
}

void TextureCache::GarbageCollectSamplers() {
    const u64 used = samplers.size();
    if (used < trigger_gc_samplers) {
        return;
    }
    std::scoped_lock lock{samplers_mutex};
    size_t deletions = 0;
    u64 below_tick = 0;
    const auto configure = [&](bool allow_aggressive) {
        const bool pressured = used >= pressure_gc_samplers;
        const bool aggressive = allow_aggressive && used >= critical_gc_samplers;
        below_tick = gc_tick - std::min<u64>(aggressive ? 160 : pressured ? 80 : 16, gc_tick);
        deletions = aggressive ? 40 : pressured ? 20 : 10;
    };
    const auto evict = [&](u64 key) {
        if (deletions == 0) {
            return true;
        }
        --deletions;
        sampler_lru.Free(samplers.at(key).lru_id);
        samplers.erase(key);
        return false;
    };
    configure(false);
    sampler_lru.ForEachItemBelow(below_tick, evict);
    if (used >= critical_gc_samplers) {
        configure(true);
        sampler_lru.ForEachItemBelow(below_tick, evict);
    }
}

} // namespace VideoCore
