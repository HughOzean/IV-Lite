#include "prefetch-budget.h"

#include <array>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <thread>

namespace {
constexpr uint64_t mib = 1024 * 1024;
constexpr uint64_t ample = 4096 * mib;

void expect(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

void testSharedReservations() {
    iv::PrefetchBudget budget;
    auto next = budget.acquire(8 * mib, ample, 2);
    auto previous = budget.acquire(4 * mib, ample, 2);
    expect(next && previous && next->limit() == 16 * mib && previous->limit() == 16 * mib,
           "neighbors did not split the aggregate cap");
    expect(!budget.acquireExact(4, 1, ample), "previously viewed frame exceeded the aggregate cap");

    auto running = next;
    next.reset();
    expect(!budget.acquire(1, ample), "cancellation freed a still-running reservation");
    expect(running->retain(3 * mib, 8 * mib, ample), "completed frame could not return excess capacity");
    auto viewed = budget.acquireExact(13 * mib, 9 * mib, ample);
    expect(viewed && viewed->limit() == 13 * mib, "could not retain an in-budget viewed still");
    expect(!running->retain(4 * mib, 8 * mib, ample), "retained allocation grew after admission");
    expect(!budget.acquireExact(4, 0, ample), "cache admitted a frame above 32 MiB");

    auto decoder = previous;
    previous->promote();
    decoder->promote();
    expect(decoder->limit() == 0 && !previous->retain(4, 0, ample),
           "promoted animation reader still charged, or became speculative again");
    auto replacement = budget.acquireExact(16 * mib, 1, ample);
    expect(replacement && !budget.acquireExact(4, 1, ample), "promoting twice skewed the totals");
}

void testMemoryPressure() {
    iv::PrefetchBudget budget;
    expect(!budget.acquire(1, 0) && !budget.acquire(0, 128 * mib), "unknown or insufficient free memory accepted");
    expect(!budget.acquire(1, ample, 0) && !budget.acquireExact(0, 1, ample), "empty reservation accepted");

    // 256 MiB free -> 128 MiB headroom, at most 32 MiB combined encoded input.
    constexpr uint64_t available = 256 * mib;
    auto viewed = budget.acquireExact(mib, 20 * mib, available);
    expect(bool(viewed), "first viewed frame rejected");
    expect(!budget.acquire(12 * mib + 1, available), "combined compressed input limit missed");
    auto next = budget.acquire(12 * mib, available);
    expect(next && next->limit() == 5 * mib, "did not reserve aggregate codec workspace");
    expect(budget.withinBudget(available) && !budget.withinBudget(available - 1), "pressure recheck missed boundary");
    expect(!next->retain(4 * mib, 12 * mib + 1, available), "growing input charge crossed reserve");
    expect(next->limit() == 5 * mib, "failed recheck dropped an in-flight charge");
    expect(!budget.acquireExact(mib, std::numeric_limits<uint64_t>::max(), available), "encoded size overflow accepted");

    next.reset();
    viewed.reset();
    expect(budget.withinBudget(0), "empty cache remains charged");
    auto restored = budget.acquire(1, ample);
    expect(restored && restored->limit() == 32 * mib, "releasing the last cached frame did not restore the budget");
}

void testLargeViewport() {
    constexpr unsigned w = 3840, h = 2160;
    constexpr uint64_t pixels = uint64_t(w) * h, bytes = pixels * 4;
    const auto spare = iv::PrefetchBudget::spareAfterViewport(w, h, ample);
    expect(pixels > spare / 4 && spare == 32 * mib - bytes, "4K should warm the preferred direction first");
    expect(iv::PrefetchBudget::spareAfterViewport(1920, 1080, ample) >= 1920 * 1080 * 4,
           "1080p should still warm both directions concurrently");
    expect(iv::PrefetchBudget::spareAfterViewport(UINT32_MAX, UINT32_MAX, ample) == 0,
           "viewport byte calculation overflowed");
    expect(iv::PrefetchBudget::spareAfterViewport(1920, 1080, 128 * mib) == 0,
           "viewport planning ignored memory pressure");
    iv::PrefetchBudget budget;
    auto preferred = budget.acquire(2 * mib, ample);
    expect(preferred && preferred->retain(bytes, 0, ample), "4K preferred frame could not be retained");
    auto opposite = budget.acquire(mib, ample);
    expect(opposite && opposite->limit() == spare, "opposite direction exceeded remaining capacity");
}

void testConcurrentAdmission() {
    iv::PrefetchBudget budget;
    std::array<std::shared_ptr<iv::PrefetchReservation>, 8> results;
    std::array<std::thread, 8> workers;
    for (size_t i = 0; i < workers.size(); ++i)
        workers[i] = std::thread([&, i] { results[i] = budget.acquire(mib, ample, 2); });
    for (auto& worker : workers) worker.join();
    unsigned admitted{};
    uint64_t sum{};
    for (const auto& token : results) {
        if (token) { ++admitted; sum += token->limit(); }
    }
    expect(admitted == 2 && sum == 32 * mib, "concurrent jobs oversubscribed or under-used the budget");
}
} // namespace

int main() {
    try {
        testSharedReservations();
        testMemoryPressure();
        testLargeViewport();
        testConcurrentAdmission();
        std::cout << "Shared frame limits, promotion, cancellation, memory pressure and concurrent admission passed.\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
