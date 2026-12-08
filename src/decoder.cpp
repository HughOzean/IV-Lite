#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "decoder.h"

#include <avif/avif.h>
#include <webp/decode.h>
#include <webp/demux.h>
#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cwctype>
#include <limits>
#include <stdexcept>
#include <utility>

namespace iv {
namespace {
using Microsoft::WRL::ComPtr;
using Bytes = std::vector<unsigned char>;
struct Size {
  unsigned w, h;
};
// fit() continues to enforce allocation and dimension limits for native animations.
constexpr Size nativeTarget{std::numeric_limits<unsigned>::max(),
                            std::numeric_limits<unsigned>::max()};
struct Rect {
  unsigned x, y, w, h;
};

void require(bool ok, const char *message) {
  if (!ok)
    throw std::runtime_error(message);
}
void check(HRESULT hr) {
  if (hr == E_OUTOFMEMORY || hr == HRESULT_FROM_WIN32(ERROR_NOT_ENOUGH_MEMORY) ||
      hr == HRESULT_FROM_WIN32(ERROR_COMMITMENT_LIMIT))
    throw std::bad_alloc();
  require(SUCCEEDED(hr), "Windows could not decode this image.");
}
void checkAvif(avifResult result) {
  if (result != AVIF_RESULT_OK)
    throw std::runtime_error(avifResultToString(result));
}
uint64_t availableMemory() {
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof(memory);
  return GlobalMemoryStatusEx(&memory)
             ? std::min(memory.ullAvailPhys, memory.ullAvailPageFile)
             : 1024ull * 1024 * 1024;
}
bool withinBudget(Size s, uint64_t bytes) {
  return !bytes || uint64_t(s.w) * s.h <= bytes / 4;
}
Size fit(Size source, Size target, uint64_t maxFrameBytes = 0) {
  require(source.w && source.h, "Empty image dimensions.");
  // Reserve room for the displayed frame, the worker, the compositor and the
  // codec.
  const double pixelBudget = static_cast<double>(std::clamp<uint64_t>(
      availableMemory() / 64, 262144, 16ull * 1024 * 1024));
  const double scale = std::min({1.0, double(std::max(1u, target.w)) / source.w,
                                 double(std::max(1u, target.h)) / source.h,
                                 std::sqrt(pixelBudget / source.w / source.h),
                                 32768.0 / std::max(source.w, source.h)});
  Size output{std::max(1u, unsigned(source.w * scale + .5)),
              std::max(1u, unsigned(source.h * scale + .5))};
  require(withinBudget(output, maxFrameBytes), "Frame exceeds the prefetch budget.");
  return output;
}
size_t length(Size s) { return size_t(s.w) * s.h * 4; }
Size swapped(Size s, bool swap) { return swap ? Size{s.h, s.w} : s; }

struct Handle {
  HANDLE value{};
  ~Handle() {
    if (value && value != INVALID_HANDLE_VALUE)
      CloseHandle(value);
  }
};
struct Mapping {
  Handle file, mapping;
  const uint8_t *data{};
  size_t size{};
  explicit Mapping(const std::wstring &path) {
    file.value = CreateFileW(path.c_str(), GENERIC_READ,
                             FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    require(file.value != INVALID_HANDLE_VALUE, "Cannot open the image file.");
    LARGE_INTEGER fileSize{};
    require(GetFileSizeEx(file.value, &fileSize) && fileSize.QuadPart > 0 &&
                static_cast<uint64_t>(fileSize.QuadPart) <=
                    std::numeric_limits<size_t>::max(),
            "Invalid file size.");
    size = static_cast<size_t>(fileSize.QuadPart);
    mapping.value =
        CreateFileMappingW(file.value, nullptr, PAGE_READONLY, 0, 0, nullptr);
    require(mapping.value != nullptr, "Cannot map the image file.");
    data = static_cast<const uint8_t *>(
        MapViewOfFile(mapping.value, FILE_MAP_READ, 0, 0, 0));
    require(data != nullptr, "Cannot map the image file.");
  }
  ~Mapping() {
    if (data)
      UnmapViewOfFile(data);
  }
  Mapping(const Mapping &) = delete;
  Mapping &operator=(const Mapping &) = delete;
};

bool flipX(unsigned orientation) {
  return orientation == 2 || orientation == 3 || orientation == 6 || orientation == 7;
}
bool flipY(unsigned orientation) {
  return orientation == 3 || orientation == 4 || orientation == 7 || orientation == 8;
}
void orient(Frame &frame, unsigned orientation) {
  if (orientation <= 1 || orientation > 8)
    return;
  const unsigned w = frame.width, h = frame.height;
  const bool mirrorX = flipX(orientation), mirrorY = flipY(orientation);
  if (orientation < 5) {
    const size_t stride = size_t(w) * 4;
    if (mirrorY) {
      for (unsigned y = 0; y < h / 2; ++y) {
        auto top = frame.pixels.data() + size_t(y) * stride;
        auto bottom = frame.pixels.data() + size_t(h - 1 - y) * stride;
        std::swap_ranges(top, top + stride, bottom);
      }
    }
    if (mirrorX) {
      for (unsigned y = 0; y < h; ++y) {
        auto row = frame.pixels.data() + size_t(y) * stride;
        for (unsigned x = 0; x < w / 2; ++x)
          std::swap_ranges(row + size_t(x) * 4, row + size_t(x + 1) * 4,
                           row + size_t(w - 1 - x) * 4);
      }
    }
    return;
  }
  // Visit a bounded set of destination rows at a time on transposed writes.
  constexpr unsigned block = 32;
  Bytes result(frame.pixels.size());
  for (unsigned top = 0; top < h; top += block) {
    for (unsigned left = 0; left < w; left += block) {
      for (unsigned y = top; y < std::min(top + block, h); ++y) {
        const unsigned dx = mirrorX ? h - 1 - y : y;
        for (unsigned x = left; x < std::min(left + block, w); ++x) {
          const unsigned dy = mirrorY ? w - 1 - x : x;
          std::memcpy(result.data() + (size_t(dy) * h + dx) * 4,
                      frame.pixels.data() + (size_t(y) * w + x) * 4, 4);
        }
      }
    }
  }
  frame.pixels.swap(result);
  std::swap(frame.width, frame.height);
  std::swap(frame.sourceWidth, frame.sourceHeight);
}

// Compose GIF/WebP subframes in display coordinates, so even an animation only
// needs one persistent viewport-sized canvas. A temporary copy is needed for
// GIF disposal 3.
class Canvas {
public:
  Size source{}, output{};
  Bytes pixels;
  void init(Size s, Size target, uint64_t maxFrameBytes) {
    source = s;
    output = fit(s, target, maxFrameBytes);
    pixels.assign(length(output), 0);
  }
  Rect rect(unsigned x, unsigned y, unsigned w, unsigned h) const {
    require(x <= source.w && w <= source.w - x && y <= source.h &&
                h <= source.h - y,
            "Invalid animation frame bounds.");
    auto edge = [](unsigned pos, unsigned dest, unsigned src) {
      return unsigned((uint64_t(pos) * dest + src / 2) / src);
    };
    unsigned left = edge(x, output.w, source.w),
             top = edge(y, output.h, source.h);
    return {left, top, edge(x + w, output.w, source.w) - left,
            edge(y + h, output.h, source.h) - top};
  }
  void fill(Rect r, std::array<unsigned char, 4> color = {}) {
    for (unsigned y = 0; y < r.h; ++y) {
      auto p = pixels.data() + (size_t(y + r.y) * output.w + r.x) * 4;
      for (unsigned x = 0; x < r.w; ++x, p += 4)
        std::memcpy(p, color.data(), 4);
    }
  }
  void draw(Rect r, const Bytes &patch, bool blend) {
    for (unsigned y = 0; y < r.h; ++y) {
      auto dst = pixels.data() + (size_t(y + r.y) * output.w + r.x) * 4;
      auto src = patch.data() + size_t(y) * r.w * 4;
      if (!blend) {
        std::memcpy(dst, src, size_t(r.w) * 4);
        continue;
      }
      for (unsigned x = 0; x < r.w; ++x, dst += 4, src += 4) {
        if (src[3] == 255)
          std::memcpy(dst, src, 4);
        else if (src[3]) {
          unsigned inv = 255 - src[3];
          for (unsigned c = 0; c < 4; ++c)
            dst[c] = static_cast<unsigned char>(
                src[c] + (unsigned(dst[c]) * inv + 127) / 255);
        }
      }
    }
  }
  void save(Rect r, Bytes &patch) const {
    const size_t rowBytes = size_t(r.w) * 4;
    patch.resize(rowBytes * r.h);
    for (unsigned y = 0; y < r.h; ++y)
      std::memcpy(patch.data() + size_t(y) * rowBytes,
                  pixels.data() + (size_t(y + r.y) * output.w + r.x) * 4, rowBytes);
  }
  void present(Frame &f, unsigned delay) const {
    f.width = output.w;
    f.height = output.h;
    f.sourceWidth = source.w;
    f.sourceHeight = source.h;
    f.delayMs = delay;
    f.pixels = pixels;
  }
};

unsigned number(IWICMetadataQueryReader *metadata, const wchar_t *name,
                unsigned fallback = 0) {
  if (!metadata)
    return fallback;
  PROPVARIANT v{};
  unsigned n = fallback;
  if (SUCCEEDED(metadata->GetMetadataByName(name, &v))) {
    if (v.vt == VT_UI1)
      n = v.bVal;
    else if (v.vt == VT_UI2)
      n = v.uiVal;
    else if (v.vt == VT_UI4)
      n = v.ulVal;
    else if (v.vt == VT_BOOL)
      n = (v.boolVal != VARIANT_FALSE);
  }
  PropVariantClear(&v);
  return n;
}

void wicPixels(IWICImagingFactory *factory, IWICBitmapSource *bitmap,
               Size out, Bytes &pixels) {
  UINT w, h;
  check(bitmap->GetSize(&w, &h));
  ComPtr<IWICBitmapSource> source(bitmap);
  if (out.w != w || out.h != h) {
    ComPtr<IWICBitmapScaler> scaler;
    check(factory->CreateBitmapScaler(&scaler));
    // WIC negotiates native decoder downscaling (notably JPEG) in this
    // pipeline.
    check(scaler->Initialize(source.Get(), out.w, out.h,
                             WICBitmapInterpolationModeFant));
    source = scaler;
  }
  ComPtr<IWICFormatConverter> converter;
  check(factory->CreateFormatConverter(&converter));
  check(converter->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA,
                              WICBitmapDitherTypeNone, nullptr, 0,
                              WICBitmapPaletteTypeCustom));
  pixels.resize(length(out));
  check(converter->CopyPixels(nullptr, out.w * 4,
                              static_cast<UINT>(pixels.size()), pixels.data()));
}

unsigned wicOrientation(IWICMetadataQueryReader *meta) {
  unsigned value = number(meta, L"/app1/ifd/{ushort=274}", number(meta, L"/ifd/{ushort=274}", 1));
  return value >= 1 && value <= 8 ? value : 1;
}

bool canReadWicSource(IWICBitmapFrameDecode *frame, Size source) {
  // Outside this range a generic codec's full-image workspace could exceed
  // several GB. A baseline JPEG can instead decode interleaved scanlines.
  if (uint64_t(source.w) * source.h <= 256ull * 1024 * 1024)
    return true;
  ComPtr<IWICJpegFrameDecode> jpeg;
  WICJpegFrameHeader header{};
  return SUCCEEDED(frame->QueryInterface(IID_PPV_ARGS(jpeg.GetAddressOf()))) &&
         SUCCEEDED(jpeg->GetFrameHeader(&header)) && header.ScanType == WICJpegScanTypeInterleaved;
}

Size thumbnailPreview(IWICImagingFactory *factory, IWICBitmapFrameDecode *frame, Size target, Bytes &pixels) {
  ComPtr<IWICBitmapSource> thumbnail;
  require(SUCCEEDED(frame->GetThumbnail(&thumbnail)), "This oversized image has no readable embedded preview.");
  Size native{};
  check(thumbnail->GetSize(&native.w, &native.h));
  require(uint64_t(native.w) * native.h <= 16ull * 1024 * 1024, "Embedded preview exceeds its memory budget.");
  target = fit(native, target);
  wicPixels(factory, thumbnail.Get(), target, pixels);
  return target;
}

Size wicPreview(IWICImagingFactory *factory, IWICBitmapFrameDecode *frame,
                Size target, Bytes &pixels) {
  Size source{};
  check(frame->GetSize(&source.w, &source.h));
  if (!canReadWicSource(frame, source))
    return thumbnailPreview(factory, frame, target, pixels);
  // A codec may need much more scratch space than the requested BGRA surface.
  // Release failed allocations before retrying at a lower resolution.
  for (;;) {
    try {
      wicPixels(factory, frame, target, pixels);
      return target;
    } catch (const std::bad_alloc &) {
      Bytes{}.swap(pixels);
      if (std::max(target.w, target.h) <= 512)
        return thumbnailPreview(factory, frame, target, pixels);
      target = {std::max(1u, target.w / 2), std::max(1u, target.h / 2)};
    }
  }
}

void openWic(const std::wstring &path, ComPtr<IWICImagingFactory> &factory, ComPtr<IWICBitmapDecoder> &decoder) {
  check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(factory.GetAddressOf())));
  check(factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ,
                                           WICDecodeMetadataCacheOnDemand, &decoder));
}

class WicDecoder final : public Decoder {
  ComPtr<IWICImagingFactory> factory;
  ComPtr<IWICBitmapDecoder> decoder;
  Size target;
  uint64_t maxFrameBytes;
  unsigned count = 1, index = 0, disposal = 0;
  Rect previous{};
  Canvas canvas;
  Bytes saved;
  std::array<unsigned char, 4> background{}, previousBackground{};
  bool gif = false, icon = false;

public:
  WicDecoder(const std::wstring &path, Size goal, bool nativeAnimation, uint64_t budget)
      : target(goal), maxFrameBytes(budget) {
    openWic(path, factory, decoder);
    GUID format{};
    check(decoder->GetContainerFormat(&format));
    gif = IsEqualGUID(format, GUID_ContainerFormatGif);
    icon = IsEqualGUID(format, GUID_ContainerFormatIco);
    if (gif || icon) {
      check(decoder->GetFrameCount(&count));
      require(count > 0 && count <= 100000, "Invalid frame count.");
    }
    if (gif) {
      ComPtr<IWICMetadataQueryReader> meta;
      check(decoder->GetMetadataQueryReader(&meta));
      canvas.init({number(meta.Get(), L"/logscrdesc/Width"),
                   number(meta.Get(), L"/logscrdesc/Height")},
                  nativeAnimation && count > 1 ? nativeTarget : target, maxFrameBytes);
      if (number(meta.Get(), L"/logscrdesc/GlobalColorTableFlag")) {
        ComPtr<IWICPalette> palette;
        WICColor colors[256]{};
        UINT actual{};
        unsigned bg = number(meta.Get(), L"/logscrdesc/BackgroundColorIndex");
        if (SUCCEEDED(factory->CreatePalette(&palette)) &&
            SUCCEEDED(decoder->CopyPalette(palette.Get())) &&
            SUCCEEDED(palette->GetColors(256, colors, &actual)) &&
            bg < actual) {
          WICColor color = colors[bg];
          background = {static_cast<unsigned char>(color),
                        static_cast<unsigned char>(color >> 8),
                        static_cast<unsigned char>(color >> 16), 255};
        }
      }
    }
  }
  bool animated() const noexcept override { return gif && count > 1; }
  void rewind() override {
    index = 0;
    disposal = 0;
    saved.clear();
    // next() initializes the GIF canvas from the first frame's transparency.
  }
  bool next(Frame &f) override {
    if (index >= count)
      return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    check(decoder->GetFrame(index, &frame));
    UINT w, h;
    check(frame->GetSize(&w, &h));
    if (icon) {
      // ICO frames are alternate resolutions of one icon.
      for (unsigned i = 1; i < count; ++i) {
        ComPtr<IWICBitmapFrameDecode> candidate;
        UINT cw{}, ch{};
        if (SUCCEEDED(decoder->GetFrame(i, &candidate)) &&
            SUCCEEDED(candidate->GetSize(&cw, &ch)) &&
            uint64_t(cw) * ch > uint64_t(w) * h) {
          frame = candidate;
          w = cw;
          h = ch;
        }
      }
      index = count - 1; // Emit only the chosen resolution, also after rewind().
    }
    ComPtr<IWICMetadataQueryReader> meta;
    frame->GetMetadataQueryReader(&meta);
    if (!gif) {
      unsigned orientation = wicOrientation(meta.Get());
      Size out =
          fit({w, h}, swapped(target, orientation >= 5 && orientation <= 8), maxFrameBytes);
      if (!withinBudget({w, h}, maxFrameBytes)) {
        // A baseline JPEG may decode a reduced image directly. For other large
        // sources, defer to the foreground rather than risking a full-image workspace.
        ComPtr<IWICJpegFrameDecode> jpeg;
        ComPtr<IWICBitmapSourceTransform> transform;
        WICJpegFrameHeader header{};
        Size reduced = out;
        require(SUCCEEDED(frame.As(&jpeg)) && SUCCEEDED(jpeg->GetFrameHeader(&header)) &&
                    header.ScanType == WICJpegScanTypeInterleaved && SUCCEEDED(frame.As(&transform)) &&
                    SUCCEEDED(transform->GetClosestSize(&reduced.w, &reduced.h)) && withinBudget(reduced, maxFrameBytes),
                "WIC source exceeds the prefetch budget.");
      }
      out = wicPreview(factory.Get(), frame.Get(), out, f.pixels);
      f.width = out.w;
      f.height = out.h;
      f.sourceWidth = w;
      f.sourceHeight = h;
      f.delayMs = 0;
      orient(f, orientation);
    } else {
      require(withinBudget({w, h}, maxFrameBytes), "GIF source frame exceeds the prefetch budget.");
      const auto fill = number(meta.Get(), L"/grctlext/TransparencyFlag")
                            ? std::array<unsigned char, 4>{}
                            : background;
      if (!index)
        canvas.fill({0, 0, canvas.output.w, canvas.output.h}, fill);
      if (disposal == 2)
        canvas.fill(previous, previousBackground);
      else if (disposal == 3 && !saved.empty())
        canvas.draw(previous, saved, false);
      saved.clear();
      disposal = number(meta.Get(), L"/grctlext/Disposal");
      previous = canvas.rect(number(meta.Get(), L"/imgdesc/Left"),
                             number(meta.Get(), L"/imgdesc/Top"), w, h);
      previousBackground = fill;
      if (previous.w && previous.h) {
        if (disposal == 3)
          canvas.save(previous, saved);
        Bytes patch;
        require(canReadWicSource(frame.Get(), {w, h}), "GIF frame exceeds its decode budget.");
        wicPixels(factory.Get(), frame.Get(), {previous.w, previous.h}, patch);
        canvas.draw(previous, patch, true);
      }
      const unsigned delay = number(meta.Get(), L"/grctlext/Delay") * 10;
      canvas.present(f, delay <= 10 ? 100 : delay);
    }
    ++index;
    return true;
  }
};

unsigned exifOrientation(const uint8_t *bytes, size_t size) {
  if (size >= 6 && !std::memcmp(bytes, "Exif\0\0", 6)) {
    bytes += 6;
    size -= 6;
  }
  if (size < 8)
    return 1;
  bool little = bytes[0] == 'I' && bytes[1] == 'I';
  if (!little && !(bytes[0] == 'M' && bytes[1] == 'M'))
    return 1;
  auto u16 = [&](size_t pos) -> unsigned {
    return little ? bytes[pos] | (bytes[pos + 1] << 8)
                  : (bytes[pos] << 8) | bytes[pos + 1];
  };
  auto u32 = [&](size_t pos) -> uint32_t {
    return little ? u16(pos) | (u16(pos + 2) << 16)
                  : (u16(pos) << 16) | u16(pos + 2);
  };
  if (u16(2) != 42)
    return 1;
  size_t offset = u32(4);
  if (offset > size - 2)
    return 1;
  unsigned entries = u16(offset);
  size_t start = offset + 2;
  if (entries > (size - start) / 12)
    return 1;
  for (unsigned i = 0; i < entries; ++i) {
    size_t p = start + i * 12;
    if (u16(p) == 274 && u16(p + 2) == 3 && u32(p + 4) == 1) {
      unsigned tag = u16(p + 8);
      if (tag >= 1 && tag <= 8)
        return tag;
    }
  }
  return 1;
}
void webpPixels(const uint8_t *bytes, size_t size, Size out, Bytes &pixels) {
  WebPDecoderConfig config{};
  require(WebPInitDecoderConfig(&config) != 0, "WebP initialization failed.");
  require(WebPGetFeatures(bytes, size, &config.input) == VP8_STATUS_OK,
          "Invalid WebP frame.");
  pixels.resize(length(out));
  config.options.use_threads = 1;
  config.options.use_scaling =
      out.w != static_cast<unsigned>(config.input.width) ||
      out.h != static_cast<unsigned>(config.input.height);
  config.options.scaled_width = static_cast<int>(out.w);
  config.options.scaled_height = static_cast<int>(out.h);
  config.output.colorspace = MODE_bgrA;
  config.output.is_external_memory = 1;
  config.output.u.RGBA.rgba = pixels.data();
  config.output.u.RGBA.stride = static_cast<int>(out.w * 4);
  config.output.u.RGBA.size = pixels.size();
  auto status = WebPDecode(bytes, size, &config);
  WebPFreeDecBuffer(&config.output);
  require(status == VP8_STATUS_OK, "Could not decode WebP frame.");
}

class WebDecoder final : public Decoder {
  Mapping file;
  std::unique_ptr<WebPDemuxer, decltype(&WebPDemuxDelete)> demux{
      nullptr, &WebPDemuxDelete};
  unsigned index = 0, count = 0, orientation = 1;
  Size source{}, out{};
  Canvas canvas;
  Rect previous{};
  bool clearPrevious = false;

public:
  WebDecoder(const std::wstring &path, Size target, bool nativeAnimation, uint64_t maxFrameBytes) : file(path) {
    WebPData data{file.data, file.size};
    demux.reset(WebPDemux(&data));
    require(demux != nullptr, "Invalid WebP container.");
    count = WebPDemuxGetI(demux.get(), WEBP_FF_FRAME_COUNT);
    require(count && count <= 100000, "Invalid WebP frame count.");
    WebPChunkIterator chunk{};
    if (WebPDemuxGetChunk(demux.get(), "EXIF", 1, &chunk)) {
      orientation = exifOrientation(chunk.chunk.bytes, chunk.chunk.size);
      WebPDemuxReleaseChunkIterator(&chunk);
    }
    source = {WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_WIDTH),
              WebPDemuxGetI(demux.get(), WEBP_FF_CANVAS_HEIGHT)};
    // WebP lossless and alpha decoding can need native-sized work buffers.
    require(withinBudget(source, maxFrameBytes), "WebP source exceeds the prefetch budget.");
    target = swapped(target, orientation >= 5);
    if (WebPDemuxGetI(demux.get(), WEBP_FF_FORMAT_FLAGS) & ANIMATION_FLAG) {
      canvas.init(source, nativeAnimation && count > 1 ? nativeTarget : target, maxFrameBytes);
      out = canvas.output;
    } else
      out = fit(source, target, maxFrameBytes);
  }
  bool animated() const noexcept override { return count > 1; }
  void rewind() override {
    index = 0;
    clearPrevious = false;
    std::fill(canvas.pixels.begin(), canvas.pixels.end(), 0);
  }
  bool next(Frame &f) override {
    if (index >= count)
      return false;
    if (canvas.pixels.empty()) {
      webpPixels(file.data, file.size, out, f.pixels);
      f.width = out.w;
      f.height = out.h;
      f.sourceWidth = source.w;
      f.sourceHeight = source.h;
      f.delayMs = 0;
    } else {
      if (clearPrevious)
        canvas.fill(previous);
      struct Iter {
        WebPIterator it{};
        ~Iter() { WebPDemuxReleaseIterator(&it); }
      } iter;
      require(WebPDemuxGetFrame(demux.get(), static_cast<int>(index + 1),
                                &iter.it) != 0,
              "Missing WebP frame.");
      auto &part = iter.it;
      previous =
          canvas.rect(part.x_offset, part.y_offset, part.width, part.height);
      if (previous.w && previous.h) {
        Bytes patch;
        webpPixels(part.fragment.bytes, part.fragment.size,
                   {previous.w, previous.h}, patch);
        canvas.draw(previous, patch, part.blend_method == WEBP_MUX_BLEND);
      }
      clearPrevious = part.dispose_method == WEBP_MUX_DISPOSE_BACKGROUND;
      canvas.present(f, part.duration <= 10 ? 100u : unsigned(part.duration));
    }
    orient(f, orientation);
    ++index;
    return true;
  }
};

class AvifDecoder final : public Decoder {
  Mapping file;
  Size target;
  uint64_t maxFrameBytes;
  std::unique_ptr<avifDecoder, decltype(&avifDecoderDestroy)> decoder{
      avifDecoderCreate(), &avifDecoderDestroy};

public:
  AvifDecoder(const std::wstring &path, Size goal, bool nativeAnimation, uint64_t budget)
      : file(path), target(goal), maxFrameBytes(budget) {
    require(decoder != nullptr, "Could not initialize AVIF decoder.");
    decoder->maxThreads = 2;
    decoder->ignoreExif = AVIF_TRUE;
    decoder->ignoreXMP = AVIF_TRUE;
    // AV1 must decode reference YUV surfaces even for a small preview.
    const uint64_t memory = availableMemory();
    decoder->imageSizeLimit = static_cast<uint32_t>(std::clamp<uint64_t>(
        memory / 32, 1048576, 64ull * 1024 * 1024));
    if (maxFrameBytes) {
      // The cache reserves working space beyond the stored BGRA raster. Give
      // AV1 references at most four frame budgets, 128 MiB or 1/8 of free RAM.
      const uint64_t workBytes = std::min(memory / 8, std::min<uint64_t>(maxFrameBytes, 32ull * 1024 * 1024) * 4);
      const uint64_t sourceLimit = workBytes / 32;
      require(sourceLimit > 0, "AVIF source exceeds the prefetch budget.");
      decoder->imageSizeLimit = static_cast<uint32_t>(std::min<uint64_t>(decoder->imageSizeLimit, sourceLimit));
    }
    decoder->imageCountLimit = 100000;
    checkAvif(avifDecoderSetIOMemory(decoder.get(), file.data, file.size));
    checkAvif(avifDecoderParse(decoder.get()));
    if (maxFrameBytes) {
      const auto* image = decoder->image;
      require(image && image->width && image->height &&
                  uint64_t(image->width) * image->height <= decoder->imageSizeLimit,
              "AVIF source exceeds the prefetch budget.");
    }
    if (nativeAnimation && decoder->imageCount > 1) target = nativeTarget;
  }
  bool animated() const noexcept override { return decoder->imageCount > 1; }
  void rewind() override { checkAvif(avifDecoderReset(decoder.get())); }
  bool next(Frame &f) override {
    auto result = avifDecoderNextImage(decoder.get());
    if (result == AVIF_RESULT_NO_IMAGES_REMAINING)
      return false;
    checkAvif(result);
    const avifImage *image = decoder->image;
    avifDiagnostics diagnostics{};
    avifCropRect crop{0, 0, image->width, image->height};
    if (image->transformFlags & AVIF_TRANSFORM_CLAP) {
      avifCropRect adjusted{};
      if (avifCropRectConvertCleanApertureBox(&adjusted, &image->clap,
                                              image->width, image->height,
                                              image->yuvFormat, &diagnostics))
        crop = adjusted;
    }
    const unsigned rotation = (image->transformFlags & AVIF_TRANSFORM_IROT)
                                  ? image->irot.angle % 4
                                  : 0;
    // Each row maps anticlockwise quarter turns to EXIF axis transforms.
    constexpr unsigned orientations[][4] = {
        {1, 8, 3, 6}, {4, 5, 2, 7}, {2, 7, 4, 5}};
    const unsigned mirror = (image->transformFlags & AVIF_TRANSFORM_IMIR)
                                ? (image->imir.axis ? 2u : 1u)
                                : 0u;
    const unsigned orientation = orientations[mirror][rotation];
    Size out =
        fit({crop.width, crop.height}, swapped(target, orientation >= 5), maxFrameBytes);
    std::unique_ptr<avifImage, decltype(&avifImageDestroy)> view(
        avifImageCreateEmpty(), &avifImageDestroy);
    require(view != nullptr, "Could not allocate AVIF image.");
    // Borrow planes into a view. Scaling this view leaves the decoder's
    // temporal reference image intact and avoids converting a full-sized image
    // to BGRA.
    checkAvif(avifImageSetViewRect(view.get(), image, &crop));
    if (out.w != crop.width || out.h != crop.height)
      checkAvif(avifImageScale(view.get(), out.w, out.h, &diagnostics));
    avifRGBImage rgb{};
    avifRGBImageSetDefaults(&rgb, view.get());
    rgb.format = AVIF_RGB_FORMAT_BGRA;
    rgb.depth = 8;
    rgb.alphaPremultiplied = AVIF_TRUE;
    f.pixels.resize(length(out));
    rgb.pixels = f.pixels.data();
    rgb.rowBytes = out.w * 4;
    checkAvif(avifImageYUVToRGB(view.get(), &rgb));
    f.width = out.w;
    f.height = out.h;
    f.sourceWidth = crop.width;
    f.sourceHeight = crop.height;
    f.delayMs = static_cast<unsigned>(std::clamp(
        decoder->imageTiming.duration * 1000.0 + .5, 1.0, 2147483647.0));
    orient(f, orientation);
    return true;
  }
};
std::wstring extension(const std::wstring &path) {
  auto dot = path.find_last_of(L'.');
  std::wstring ext = dot == std::wstring::npos ? L"" : path.substr(dot);
  std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t c) {
    return static_cast<wchar_t>(std::towlower(c));
  });
  return ext;
}
} // namespace

std::unique_ptr<Decoder> Decoder::open(const std::wstring &path,
                                       unsigned targetWidth,
                                       unsigned targetHeight, bool nativeAnimation, uint64_t maxFrameBytes) {
  const auto ext = extension(path);
  const Size target{targetWidth, targetHeight};
  if (ext == L".webp")
    return std::make_unique<WebDecoder>(path, target, nativeAnimation, maxFrameBytes);
  if (ext == L".avif" || ext == L".avifs")
    return std::make_unique<AvifDecoder>(path, target, nativeAnimation, maxFrameBytes);
  return std::make_unique<WicDecoder>(path, target, nativeAnimation, maxFrameBytes);
}

bool Decoder::region(const std::wstring &path, Region area, unsigned targetWidth,
                     unsigned targetHeight, Frame &result) {
  if (!area.width || !area.height || !targetWidth || !targetHeight ||
      uint64_t(area.width) * area.height > 64ull * 1024 * 1024)
    return false;
  try {
    const auto ext = extension(path);
    if (ext == L".avif" || ext == L".avifs" || ext == L".webp" || ext == L".gif" || ext == L".ico")
      return false;

    ComPtr<IWICImagingFactory> factory;
    ComPtr<IWICBitmapDecoder> decoder;
    openWic(path, factory, decoder);
    GUID format{};
    check(decoder->GetContainerFormat(&format));
    if (!IsEqualGUID(format, GUID_ContainerFormatJpeg) && !IsEqualGUID(format, GUID_ContainerFormatPng) &&
        !IsEqualGUID(format, GUID_ContainerFormatBmp) && !IsEqualGUID(format, GUID_ContainerFormatTiff) &&
        !IsEqualGUID(format, GUID_ContainerFormatWmp))
      return false;

    ComPtr<IWICBitmapFrameDecode> bitmap;
    check(decoder->GetFrame(0, &bitmap));
    Size native{};
    check(bitmap->GetSize(&native.w, &native.h));
    if (std::max(native.w, native.h) > static_cast<unsigned>(INT_MAX) || !canReadWicSource(bitmap.Get(), native))
      return false;

    ComPtr<IWICMetadataQueryReader> meta;
    bitmap->GetMetadataQueryReader(&meta);
    const unsigned orientation = wicOrientation(meta.Get());
    const bool transpose = orientation >= 5;
    Size display = swapped(native, transpose);
    if (area.x > display.w || area.width > display.w - area.x ||
        area.y > display.h || area.height > display.h - area.y)
      return false;

    // Invert the display transform on rectangle edges, clip the source and
    // then apply the same transform as the overview to the small tile.
    if (flipX(orientation)) area.x = display.w - area.x - area.width;
    if (flipY(orientation)) area.y = display.h - area.y - area.height;
    if (transpose) {
      std::swap(area.x, area.y);
      std::swap(area.width, area.height);
    }
    const WICRect rect{static_cast<INT>(area.x), static_cast<INT>(area.y),
                       static_cast<INT>(area.width), static_cast<INT>(area.height)};
    ComPtr<IWICBitmapClipper> clipped;
    check(factory->CreateBitmapClipper(&clipped));
    check(clipped->Initialize(bitmap.Get(), &rect));
    const auto out = fit({area.width, area.height}, swapped({targetWidth, targetHeight}, transpose));
    Frame tile;
    wicPixels(factory.Get(), clipped.Get(), out, tile.pixels);
    tile.width = out.w;
    tile.height = out.h;
    tile.sourceWidth = native.w;
    tile.sourceHeight = native.h;
    orient(tile, orientation);
    result = std::move(tile);
    return true;
  } catch (const std::exception &) {
    return false;
  }
}
} // namespace iv
