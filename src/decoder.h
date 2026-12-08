#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace iv {
struct Region {
  unsigned x{}, y{}, width{}, height{}; // Coordinates after EXIF orientation.
};

struct Frame {
  unsigned width{}, height{}; // Decoded pixels, top down, premultiplied BGRA.
  unsigned sourceWidth{},
      sourceHeight{}; // Original dimensions after orientation.
  unsigned delayMs{};
  std::vector<unsigned char> pixels;
};

// A decoder belongs to one COM-initialized thread.
class Decoder {
public:
  virtual ~Decoder() = default;
  // An optional prefetch budget rejects oversized rasters before allocation.
  static std::unique_ptr<Decoder>
  open(const std::wstring &path, unsigned targetWidth, unsigned targetHeight,
       bool nativeAnimation = false, uint64_t maxFrameBytes = 0);
  // Read a detail tile on a COM-initialized worker. A false result leaves the
  // caller's preview intact if the codec cannot supply this region.
  static bool region(const std::wstring &path, Region area, unsigned targetWidth,
                     unsigned targetHeight, Frame &result);
  virtual bool next(Frame &frame) = 0;
  // Reset composition and read the first frame again on the next call to next().
  virtual void rewind() = 0;
  virtual bool animated() const noexcept = 0;
};
} // namespace iv
