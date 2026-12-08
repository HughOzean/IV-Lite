#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <mutex>
#include <new>

#ifdef _WIN32
#include <windows.h>
#endif

namespace iv {

#ifdef _WIN32
inline uint64_t availableCacheMemory() {
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof(memory);
    if (!GlobalMemoryStatusEx(&memory)) return 0;
    return (std::min)(memory.ullAvailPhys, memory.ullAvailPageFile);
}
#endif

namespace prefetch_detail {
struct Accounting {
    std::mutex mutex;
    uint64_t frames{};
    uint64_t files{};

    // Keep 128 MiB free. Compressed inputs may use at most 1/4 of the
    // remainder. The 16:1 working-space margin covers both codec lanes.
    static uint64_t rasterLimit(uint64_t available, uint64_t files, uint64_t added) {
        constexpr uint64_t mib = 1024 * 1024;
        if (available <= 128 * mib) return 0;
        const uint64_t spare = available - 128 * mib;
        if (files > spare / 4 || added > spare / 4 - files) return 0;
        return (std::min<uint64_t>)(32 * mib, (spare - files - added) / 16);
    }
};
} // namespace prefetch_detail

// Share the same reservation between a queued job, decoder worker and ready
// cache entry. Cancelling the queue cannot release a worker's live allocation.
class PrefetchReservation {
public:
    PrefetchReservation(const PrefetchReservation&) = delete;
    PrefetchReservation& operator=(const PrefetchReservation&) = delete;

    ~PrefetchReservation() { if (accounting_) promote(); }

    // After a successful cache handoff the frame and any animation reader
    // belong to the foreground. All aliases must stop charging them at once.
    void promote() {
        std::lock_guard lock(accounting_->mutex);
        accounting_->frames -= bytes_;
        accounting_->files -= fileBytes_;
        bytes_ = 0;
        fileBytes_ = 0;
    }

    uint64_t limit() const {
        std::lock_guard lock(accounting_->mutex);
        return bytes_;
    }

    // Replace the reserved capacity with the actual vector capacity. A false
    // result leaves the old reservation held until the caller discards it.
    bool retain(uint64_t actualBytes, uint64_t fileBytes, uint64_t availableBytes) {
        std::lock_guard lock(accounting_->mutex);
        if (actualBytes < 4 || actualBytes > bytes_) return false;
        const uint64_t otherFiles = accounting_->files - fileBytes_;
        const uint64_t capacity = prefetch_detail::Accounting::rasterLimit(availableBytes, otherFiles, fileBytes);
        const uint64_t total = accounting_->frames - bytes_ + actualBytes;
        if (total > capacity) return false;
        accounting_->frames = total;
        accounting_->files = otherFiles + fileBytes;
        bytes_ = actualBytes;
        fileBytes_ = fileBytes;
        return true;
    }

private:
    friend class PrefetchBudget;
    PrefetchReservation() = default;
    std::shared_ptr<prefetch_detail::Accounting> accounting_;
    uint64_t bytes_{};
    uint64_t fileBytes_{};
};

class PrefetchBudget {
public:
    // Capacity left for the other direction if the preferred image fills the viewport.
    static uint64_t spareAfterViewport(unsigned width, unsigned height, uint64_t availableBytes) {
        const auto total = prefetch_detail::Accounting::rasterLimit(availableBytes, 0, 0);
        const auto pixels = uint64_t(width) * height;
        return pixels > total / 4 ? 0 : total - pixels * 4;
    }

    PrefetchBudget() noexcept {
        try { accounting_ = std::make_shared<prefetch_detail::Accounting>(); }
        catch (const std::bad_alloc&) {} // The foreground can operate without a cache.
    }
    // Share the available raster budget across the desired number of neighbors.
    // Existing reservations are counted even when their jobs were superseded.
    std::shared_ptr<PrefetchReservation> acquire(uint64_t fileBytes, uint64_t availableBytes,
                                                 unsigned slots = 1) {
        if (!slots) return {};
        return reserve(0, fileBytes, availableBytes, slots);
    }

    // An already decoded still needs only its exact vector capacity. Avoid
    // reserving an unused slot's full share merely to move that frame into it.
    std::shared_ptr<PrefetchReservation> acquireExact(uint64_t bytes, uint64_t fileBytes,
                                                      uint64_t availableBytes) {
        if (bytes < 4) return {};
        return reserve(bytes, fileBytes, availableBytes, 1);
    }

    bool withinBudget(uint64_t availableBytes) const {
        if (!accounting_) return true;
        std::lock_guard lock(accounting_->mutex);
        return accounting_->frames <= prefetch_detail::Accounting::rasterLimit(availableBytes, accounting_->files, 0);
    }

private:
    std::shared_ptr<prefetch_detail::Accounting> accounting_;

    std::shared_ptr<PrefetchReservation> reserve(uint64_t exactBytes, uint64_t fileBytes,
                                                uint64_t availableBytes, unsigned slots) {
        if (!accounting_) return {};
        std::lock_guard lock(accounting_->mutex);
        const auto total = prefetch_detail::Accounting::rasterLimit(availableBytes, accounting_->files, fileBytes);
        if (accounting_->frames >= total) return {};
        const auto left = total - accounting_->frames;
        const auto bytes = exactBytes ? exactBytes : (std::min)(left, total / slots);
        if (bytes < 4 || bytes > left) return {};

        // Tracking itself is optional under pressure. Link the new token to the
        // totals only after both allocations succeed.
        std::shared_ptr<PrefetchReservation> ticket;
        try { ticket.reset(new PrefetchReservation()); }
        catch (const std::bad_alloc&) { return {}; }
        ticket->accounting_ = accounting_;
        ticket->bytes_ = bytes;
        ticket->fileBytes_ = fileBytes;
        accounting_->frames += bytes;
        accounting_->files += fileBytes;
        return ticket;
    }
};
} // namespace iv
