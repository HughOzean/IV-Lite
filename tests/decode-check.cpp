#include "decoder.h"

#include <windows.h>
#include <objbase.h>
#include <psapi.h>

#include <array>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>

namespace fs = std::filesystem;

void expect(bool valid, const char* what) {
    if (!valid) throw std::runtime_error(what);
}

void test(const fs::path& file, unsigned width, unsigned height, unsigned length,
          unsigned viewportWidth, unsigned viewportHeight, bool checkColors = true, bool nativeAnimation = false) {
    const auto start = std::chrono::steady_clock::now();
    std::cout << "Opening " << file.filename().string() << std::endl;
    auto decoder = iv::Decoder::open(file.wstring(), viewportWidth, viewportHeight, nativeAnimation);
    expect(decoder->animated() == (length > 1), "wrong animation flag");
    constexpr std::array<unsigned, 3> channels{2, 1, 0}; // red, green, blue in BGRA
    constexpr std::array<unsigned, 3> delays{110, 220, 330};
    iv::Frame frame;
    std::vector<iv::Frame> animation;
    for (unsigned n = 0; n < length; ++n) {
        expect(decoder->next(frame), "missing frame");
        expect(frame.sourceWidth == width && frame.sourceHeight == height, "wrong oriented source size");
        if (nativeAnimation && length > 1)
            expect(frame.width == width && frame.height == height, "animation lost detail at actual size");
        else
            expect(frame.width && frame.width <= viewportWidth && frame.height && frame.height <= viewportHeight, "wrong output bounds");
        expect(frame.pixels.size() == static_cast<size_t>(frame.width) * frame.height * 4, "wrong pixel buffer size");
        if (checkColors) {
            const auto* pixel = frame.pixels.data() + (frame.pixels.size() / 8) * 4;
            expect(pixel[channels[n]] > 150 && pixel[3] == 255, "wrong color or opacity");
            expect(pixel[(channels[n] + 1) % 3] < 140, "wrong channel order");
        }
        if (length > 1) {
            expect(frame.delayMs == delays[n], "wrong frame duration");
            animation.push_back(frame);
        }
    }
    expect(!decoder->next(frame), "unexpected extra frame");
    if (!animation.empty()) {
        decoder->rewind();
        for (const auto& original : animation) {
            expect(decoder->next(frame) && frame.pixels == original.pixels &&
                   frame.delayMs == original.delayMs && frame.width == original.width &&
                   frame.height == original.height, "rewind changed an animation frame");
        }
        expect(!decoder->next(frame), "rewound animation has unexpected extra frames");
    }
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - start).count();
    std::cout << file.filename().string() << " -> " << frame.width << " x " << frame.height << ", " << ms << " ms" << std::endl;
}

void testGifRestore(const fs::path& path) {
    // Two overlapping, partly transparent patches both request restore-to-previous.
    constexpr const char* rows[][6] = {
        {"........", ".RRRR...", ".RRRR...", ".RRRR...", "........", "........"},
        {"........", ".RGRR...", ".RGGR...", ".RRRR...", "........", "........"},
        {"........", ".RRRR...", ".BBRR...", ".RBBR...", "........", "........"},
        {"........", ".RRRR...", ".RRRR...", ".RRRR...", "........", ".......G"},
    };
    auto decoder = iv::Decoder::open(path.wstring(), 8, 6, true);
    iv::Frame frame;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) decoder->rewind();
        for (const auto& rowsForFrame : rows) {
            expect(decoder->next(frame) && frame.width == 8 && frame.height == 6,
                   "incorrect GIF disposal frame");
            for (unsigned y = 0; y < 6; ++y) {
                for (unsigned x = 0; x < 8; ++x) {
                    const char color = rowsForFrame[y][x];
                    const auto* p = frame.pixels.data() + (y * 8 + x) * 4;
                    expect(p[0] == (color == 'B' ? 255 : 0) && p[1] == (color == 'G' ? 255 : 0) &&
                           p[2] == (color == 'R' ? 255 : 0) && p[3] == (color == '.' ? 0 : 255),
                           "incorrect restored GIF patch or stale canvas after rewind");
                }
            }
        }
        expect(!decoder->next(frame), "unexpected extra GIF disposal frame");
    }
}

void testTile(const fs::path& path, iv::Region area, unsigned sourceWidth, unsigned sourceHeight) {
    iv::Frame frame;
    expect(iv::Decoder::region(path.wstring(), area, 24, 24, frame), "viewport detail unavailable");
    expect(frame.sourceWidth == sourceWidth && frame.sourceHeight == sourceHeight, "incorrect oriented tile source");
    expect(frame.width == 24 && frame.height == 24 && frame.pixels.size() == 24 * 24 * 4, "wrong viewport dimensions");
    const auto* pixel = frame.pixels.data() + (12 * 24 + 12) * 4;
    expect(pixel[2] > 180 && pixel[0] < 100 && pixel[3] == 255, "tile selected wrong source coordinates");
}

void testTransposedTile(const fs::path& path) {
    const iv::Region crop{1, 1, 61, 93}; // Spans full and partial 32-pixel blocks on both axes.
    iv::Frame frame;
    expect(iv::Decoder::region(path.wstring(), crop, crop.width, crop.height, frame) &&
           frame.width == crop.width && frame.height == crop.height, "incorrect transposed tile shape");
    for (unsigned y = 0; y < frame.height; ++y) {
        for (unsigned x = 0; x < frame.width; ++x) {
            const auto* p = frame.pixels.data() + (size_t(y) * frame.width + x) * 4;
            const bool red = x + crop.x >= 32 && y + crop.y < 32;
            expect((red ? p[2] > p[0] : p[0] > p[2]) && p[3] == 255, "incorrect transposed pixel");
        }
    }
}

void testPrefetchLimit(const fs::path& path, bool nativeAnimation, unsigned target, uint64_t limit) {
    const auto file = path.wstring();
    iv::Frame frame;
    bool rejected = false;
    try {
        auto decoder = iv::Decoder::open(file, target, target, nativeAnimation, limit);
        decoder->next(frame);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    expect(rejected && frame.pixels.empty(), "prefetch must reject before publishing pixels");
    auto foreground = iv::Decoder::open(file, target, target, nativeAnimation);
    expect(foreground->next(frame) && !frame.pixels.empty(), "prefetch rejection affected ordinary decode");
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || FAILED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return 2;
    int result = 0;
    try {
        const fs::path fixtures(argv[1]);
        for (const auto* file : {"still.jpeg", "still.png", "still.bmp", "still.tiff", "still.webp", "still.avif"})
            test(fixtures / file, 32, 16, 1, 24, 24);
        for (const auto* file : {"motion.gif", "motion.webp", "motion.avif"}) {
            test(fixtures / file, 32, 16, 3, 24, 24);
            test(fixtures / file, 32, 16, 3, 24, 24, true, true);
            testPrefetchLimit(fixtures / file, true, 4, 32 * 16 * 4 - 1);
        }
        testGifRestore(fixtures / "disposal-previous.gif");
        testPrefetchLimit(fixtures / "still.png", false, 32, 32 * 16 * 4 - 1);
        // A 1x1 AVIF output fits the cap, but its full AV1 reference planes do not.
        testPrefetchLimit(fixtures / "still.avif", false, 1, 1024);
        for (const auto* file : {"motion.gif", "motion.webp", "motion.avif", "still.png"}) {
            auto speculative = iv::Decoder::open((fixtures / file).wstring(), 32, 32, true, 32 * 16 * 12);
            iv::Frame frame;
            expect(speculative->next(frame) && frame.pixels.size() == 32 * 16 * 4, "in-budget prefetch lost native detail");
        }
        test(fixtures / "rotated.jpg", 16, 32, 1, 24, 24);
        test(fixtures / "large.jpg", 8192, 4096, 1, 640, 320, false);
        testTile(fixtures / "large.jpg", {6016, 2816, 24, 24}, 8192, 4096);
        testTile(fixtures / "rotated-tile.jpg", {36, 4, 24, 24}, 64, 96);
        testTransposedTile(fixtures / "rotated-tile.jpg");
        for (const auto* file : {"corrupt.avif", "corrupt.gif", "corrupt.webp"}) {
            bool rejected = false;
            try {
                iv::Frame frame;
                rejected = !iv::Decoder::open((fixtures/file).wstring(), 640, 480)->next(frame);
            } catch (const std::exception&) { rejected = true; }
            expect(rejected, "corrupt input accepted");
        }
        PROCESS_MEMORY_COUNTERS memory{};
        expect(GetProcessMemoryInfo(GetCurrentProcess(), &memory, sizeof(memory)), "could not read working set");
        std::cout << "Peak test-process working set: " << memory.PeakWorkingSetSize / 1048576 << " MiB\n";
        expect(memory.PeakWorkingSetSize < 192ull * 1048576, "large JPEG preview exceeded the smoke-test budget");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    CoUninitialize();
    return result;
}
