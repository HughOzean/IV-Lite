#pragma once

#include <memory>
#include <string>
#include <vector>

namespace iv {
struct Frame {
  unsigned width{}, height{}; // Decoded pixels, top down, premultiplied BGRA.
  unsigned sourceWidth{},
      sourceHeight{}; // Original dimensions after orientation.
  unsigned delayMs{};
  std::vector<unsigned char> pixels;
};

// A decoder belongs to one COM-initialized thread. Streams one pass through the
// file.
class Decoder {
public:
  virtual ~Decoder() = default;
  static std::unique_ptr<Decoder>
  open(const std::wstring &path, unsigned targetWidth, unsigned targetHeight);
  virtual bool next(Frame &frame) = 0;
  virtual bool animated() const noexcept = 0;
};
} // namespace iv
