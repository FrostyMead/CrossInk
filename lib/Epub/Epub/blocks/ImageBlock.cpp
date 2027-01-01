#include "ImageBlock.h"

#include <FontCacheManager.h>
#include <GfxRenderer.h>
#include <Logging.h>
#include <Memory.h>
#include <Serialization.h>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <utility>

#include "Epub/converters/ImageDecoderFactory.h"
#include "Epub/converters/PixelCacheBlit.h"

// Cache file format:
// - uint16_t width
// - uint16_t height
// - uint8_t pixels[...] - 2 bits per pixel, packed (4 pixels per byte), row-major order

ImageBlock::ImageBlock(std::string imagePath, std::string sourcePath, int16_t width, int16_t height)
    : imagePath(std::move(imagePath)), sourcePath(std::move(sourcePath)), width(width), height(height) {}

void* ImageBlock::extractContext = nullptr;
ImageBlock::ExtractFn ImageBlock::extractFn = nullptr;

void ImageBlock::setExtractor(void* context, ExtractFn fn) {
  extractContext = context;
  extractFn = fn;
}

bool ImageBlock::imageExists() const { return Storage.exists(imagePath.c_str()); }

namespace {

std::string getCachePath(const std::string& imagePath) {
  // Replace extension with .pxc (pixel cache)
  size_t dotPos = imagePath.rfind('.');
  if (dotPos != std::string::npos) {
    return imagePath.substr(0, dotPos) + ".pxc";
  }
  return imagePath + ".pxc";
}

bool readValidCacheHeader(FsFile& cacheFile, const int expectedWidth, const int expectedHeight, uint16_t& cachedWidth,
                          uint16_t& cachedHeight) {
  if (cacheFile.read(&cachedWidth, 2) != 2 || cacheFile.read(&cachedHeight, 2) != 2) {
    return false;
  }

  const int widthDiff = abs(cachedWidth - expectedWidth);
  const int heightDiff = abs(cachedHeight - expectedHeight);
  if (widthDiff > 1 || heightDiff > 1) {
    return false;
  }

  const size_t bytesPerRow = (cachedWidth + 3) / 4;
  const size_t expectedSize = 4 + bytesPerRow * cachedHeight;
  return cacheFile.size() >= expectedSize;
}

// Pages are deserialized afresh on each visit. Keep a bounded, allocation-free
// record so an image that failed renders its placeholder directly for the rest
// of the reader session instead of paying another placeholder refresh and
// decode. The reader clears this on entry so transient memory/storage failures
// are retried.
constexpr size_t MAX_SESSION_IMAGE_FAILURES = 16;
uint64_t failedImageHashes[MAX_SESSION_IMAGE_FAILURES];
size_t failedImageCount = 0;

uint64_t imagePathHash(const std::string& path) {
  uint64_t hash = 14695981039346656037ull;
  for (const char c : path) {
    hash ^= static_cast<uint8_t>(c);
    hash *= 1099511628211ull;
  }
  return hash;
}

bool imageFailedThisSession(const std::string& path) {
  const uint64_t hash = imagePathHash(path);
  for (size_t i = 0; i < failedImageCount; i++) {
    if (failedImageHashes[i] == hash) return true;
  }
  return false;
}

void rememberImageFailure(const std::string& path) {
  if (failedImageCount == MAX_SESSION_IMAGE_FAILURES || imageFailedThisSession(path)) return;
  failedImageHashes[failedImageCount++] = imagePathHash(path);
}

bool renderFromCache(GfxRenderer& renderer, const std::string& cachePath, int x, int y, int expectedWidth,
                     int expectedHeight) {
  FsFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  if (!readValidCacheHeader(cacheFile, expectedWidth, expectedHeight, cachedWidth, cachedHeight)) {
    LOG_ERR("IMG", "Invalid image cache: %s", cachePath.c_str());
    return false;
  }

  // Use cached dimensions for rendering (they're the actual decoded size)
  expectedWidth = cachedWidth;
  expectedHeight = cachedHeight;

  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();
  int clipXStart = 0;
  int clipYStart = 0;
  int clipXEnd = cachedWidth;
  int clipYEnd = cachedHeight;
  if (x < 0) clipXStart = -x;
  if (y < 0) clipYStart = -y;
  if (screenWidth - x < clipXEnd) clipXEnd = screenWidth - x;
  if (screenHeight - y < clipYEnd) clipYEnd = screenHeight - y;

  if (clipXStart >= clipXEnd || clipYStart >= clipYEnd) {
    LOG_DBG("IMG", "Cached image is outside screen after clipping");
    cacheFile.close();
    return true;
  }

  int renderRowStart = clipYStart;
  int renderRowEnd = clipYEnd;
  int renderColStart = clipXStart;
  int renderColEnd = clipXEnd;
  if (renderer.isStripTargetActive() &&
      !epub_pixel_cache::clampCachedRangeToStrip(renderer.getOrientation(), renderer.getDisplayHeight(), x, y,
                                                 renderer.getWriteOriginY(), renderer.getWriteRows(), renderRowStart,
                                                 renderRowEnd, renderColStart, renderColEnd)) {
    cacheFile.close();
    return true;
  }

  // Read several rows per SD access to cut per-row SdFat + storage-mutex overhead.
  const int bytesPerRow = (cachedWidth + 3) / 4;  // 2 bits per pixel, 4 pixels per byte
  const int rowsToRender = renderRowEnd - renderRowStart;
  int rowsPerRead = 4096 / bytesPerRow;
  if (rowsPerRead < 1) rowsPerRead = 1;
  if (rowsPerRead > rowsToRender) rowsPerRead = rowsToRender;
  auto readBuffer = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(rowsPerRead) * static_cast<size_t>(bytesPerRow));
  if (!readBuffer) {
    // Fall back to a single-row buffer under memory pressure.
    rowsPerRead = 1;
    readBuffer = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(bytesPerRow));
  }
  if (!readBuffer) {
    LOG_ERR("IMG", "Failed to allocate row buffer");
    cacheFile.close();
    return false;
  }

  const size_t dataOffset = 4U + static_cast<size_t>(renderRowStart) * static_cast<size_t>(bytesPerRow);
  if (!cacheFile.seek(dataOffset)) {
    LOG_ERR("IMG", "Cache seek error at row %d", renderRowStart);
    cacheFile.close();
    return false;
  }

  uint8_t* const writeTarget = renderer.getWriteTarget();
  const GfxRenderer::Orientation orientation = renderer.getOrientation();
  const GfxRenderer::RenderMode renderMode = renderer.getRenderMode();
  const int displayWidth = renderer.getDisplayWidth();
  const int displayHeight = renderer.getDisplayHeight();
  const int displayWidthBytes = renderer.getDisplayWidthBytes();
  const int originY = renderer.getWriteOriginY();
  const int clipRows = renderer.getWriteRows();

  int rowsInBuffer = 0;
  int bufferRow = 0;
  for (int row = renderRowStart; row < renderRowEnd; row++) {
    if (bufferRow >= rowsInBuffer) {
      const int toRead = (renderRowEnd - row < rowsPerRead) ? (renderRowEnd - row) : rowsPerRead;
      const size_t bytes = static_cast<size_t>(toRead) * static_cast<size_t>(bytesPerRow);
      if (cacheFile.read(readBuffer.get(), bytes) != static_cast<int>(bytes)) {
        LOG_ERR("IMG", "Cache read error at row %d", row);
        cacheFile.close();
        return false;
      }
      rowsInBuffer = toRead;
      bufferRow = 0;
    }

    const uint8_t* rowBuffer = readBuffer.get() + static_cast<size_t>(bufferRow) * static_cast<size_t>(bytesPerRow);
    bufferRow++;

    epub_pixel_cache::blitCachedRowSinglePlane(orientation, renderMode, writeTarget, displayWidth, displayHeight,
                                               displayWidthBytes, originY, clipRows, rowBuffer, y + row, x,
                                               renderColStart, renderColEnd);
  }

  cacheFile.close();
  return true;
}

}  // namespace

bool ImageBlock::hasValidCache() const {
  const auto cachePath = getCachePath(imagePath);
  FsFile cacheFile;
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth, cachedHeight;
  const bool valid = readValidCacheHeader(cacheFile, width, height, cachedWidth, cachedHeight);
  cacheFile.close();
  return valid;
}

bool ImageBlock::needsDecode() const { return !imageFailedThisSession(imagePath) && !hasValidCache(); }

void ImageBlock::clearSessionRenderFailures() { failedImageCount = 0; }

bool ImageBlock::streamCachedGrayscale(GfxRenderer& renderer, const int x, const int y, uint8_t* lsbBuf,
                                       uint8_t* msbBuf, const int stripHeightRows) const {
  if (!lsbBuf || !msbBuf || stripHeightRows <= 0 || width <= 0 || height <= 0 || imageFailedThisSession(imagePath)) {
    return false;
  }

  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();
  if (x >= screenWidth || y >= screenHeight || x + width <= 0 || y + height <= 0) {
    return false;
  }

  FsFile cacheFile;
  const std::string cachePath = getCachePath(imagePath);
  if (!Storage.openFileForRead("IMG", cachePath, cacheFile)) {
    return false;
  }

  uint16_t cachedWidth = 0;
  uint16_t cachedHeight = 0;
  if (!readValidCacheHeader(cacheFile, width, height, cachedWidth, cachedHeight)) {
    cacheFile.close();
    return false;
  }

  int clipXStart = 0;
  int clipYStart = 0;
  int clipXEnd = cachedWidth;
  int clipYEnd = cachedHeight;
  if (x < 0) clipXStart = -x;
  if (y < 0) clipYStart = -y;
  if (screenWidth - x < clipXEnd) clipXEnd = screenWidth - x;
  if (screenHeight - y < clipYEnd) clipYEnd = screenHeight - y;

  const int bytesPerRow = (cachedWidth + 3) / 4;
  int rowsPerRead = 4096 / bytesPerRow;
  if (rowsPerRead < 1) rowsPerRead = 1;
  if (rowsPerRead > cachedHeight) rowsPerRead = cachedHeight;
  // Transient read buffer reused across all strips to avoid per-strip heap churn.
  auto readBuffer = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(rowsPerRead) * static_cast<size_t>(bytesPerRow));
  if (!readBuffer) {
    rowsPerRead = 1;
    readBuffer = makeUniqueNoThrow<uint8_t[]>(static_cast<size_t>(bytesPerRow));
  }
  if (!readBuffer) {
    LOG_ERR("IMG", "Failed to allocate dual-plane row buffer");
    cacheFile.close();
    return false;
  }

  const GfxRenderer::Orientation orientation = renderer.getOrientation();
  const int displayWidth = renderer.getDisplayWidth();
  const int displayHeight = renderer.getDisplayHeight();
  const int displayWidthBytes = renderer.getDisplayWidthBytes();
  size_t currentFilePos = 4U;

  for (int stripY0 = 0; stripY0 < displayHeight; stripY0 += stripHeightRows) {
    const int rows = std::min(stripHeightRows, displayHeight - stripY0);
    const size_t stripBytes = static_cast<size_t>(rows) * static_cast<size_t>(displayWidthBytes);
    std::memset(lsbBuf, 0x00, stripBytes);
    std::memset(msbBuf, 0x00, stripBytes);

    int renderRowStart = clipYStart;
    int renderRowEnd = clipYEnd;
    int renderColStart = clipXStart;
    int renderColEnd = clipXEnd;
    if (clipXStart < clipXEnd && clipYStart < clipYEnd &&
        epub_pixel_cache::clampCachedRangeToStrip(orientation, displayHeight, x, y, stripY0, rows, renderRowStart,
                                                  renderRowEnd, renderColStart, renderColEnd)) {
      const size_t dataOffset = 4U + static_cast<size_t>(renderRowStart) * static_cast<size_t>(bytesPerRow);
      if (currentFilePos != dataOffset) {
        if (!cacheFile.seek(dataOffset)) {
          LOG_ERR("IMG", "Cache seek error during dual-plane grayscale at row %d", renderRowStart);
          cacheFile.close();
          return false;
        }
        currentFilePos = dataOffset;
      }

      int rowsInBuffer = 0;
      int bufferRow = 0;
      for (int row = renderRowStart; row < renderRowEnd; row++) {
        if (bufferRow >= rowsInBuffer) {
          const int toRead = std::min(renderRowEnd - row, rowsPerRead);
          const size_t bytes = static_cast<size_t>(toRead) * static_cast<size_t>(bytesPerRow);
          if (cacheFile.read(readBuffer.get(), bytes) != static_cast<int>(bytes)) {
            LOG_ERR("IMG", "Cache read error during dual-plane grayscale at row %d", row);
            cacheFile.close();
            return false;
          }
          currentFilePos += bytes;
          rowsInBuffer = toRead;
          bufferRow = 0;
        }

        const uint8_t* rowBuffer = readBuffer.get() + static_cast<size_t>(bufferRow) * static_cast<size_t>(bytesPerRow);
        bufferRow++;

        epub_pixel_cache::blitCachedRowDualGrayscale(orientation, lsbBuf, msbBuf, displayWidth, displayHeight,
                                                     displayWidthBytes, stripY0, rows, rowBuffer, y + row, x,
                                                     renderColStart, renderColEnd);
      }
    }

    renderer.writeGrayscalePlaneStrip(true, lsbBuf, stripY0, rows);
    renderer.writeGrayscalePlaneStrip(false, msbBuf, stripY0, rows);
  }

  cacheFile.close();
  return true;
}

void ImageBlock::renderPlaceholder(GfxRenderer& renderer, const int x, const int y, const bool foregroundBlack) const {
  renderer.fillRect(x, y, width, height, foregroundBlack);
  if (width > 2 && height > 2) {
    renderer.fillRect(x + 1, y + 1, width - 2, height - 2, !foregroundBlack);
  }
}

void ImageBlock::render(GfxRenderer& renderer, const int x, const int y, const bool foregroundBlack) {
  // The font-prewarm scan pass only accumulates glyphs; an image contributes
  // none, and its DirectPixelWriter output bypasses the renderer's scan-mode
  // suppression, so it would otherwise do a full (discarded) cache render every
  // page view. Skip it here. The image still draws in the real BW/grayscale
  // passes; on first view this just moves the one-time decode to the BW pass.
  FontCacheManager* fcm = renderer.getFontCacheManager();
  if (fcm && fcm->isScanning()) return;

  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();

  if (width <= 0 || height <= 0) {
    LOG_ERR("IMG", "Invalid image size: %dx%d", width, height);
    return;
  }

  // Reject only fully off-screen images. Decoders and cache rendering clip
  // partially visible images to the logical screen bounds.
  if (x >= screenWidth || y >= screenHeight || x + width <= 0 || y + height <= 0) {
    LOG_ERR("IMG", "Invalid render position: (%d,%d) size (%dx%d) screen (%dx%d)", x, y, width, height, screenWidth,
            screenHeight);
    return;
  }
  const bool fullyOnScreen = x >= 0 && y >= 0 && x + width <= screenWidth && y + height <= screenHeight;

  // Tiled grayscale (#2190): skip the whole image when it doesn't touch the
  // active band. The per-pixel writer already clips off-band pixels, but without
  // this each of the ~7 bands per plane re-ran the full cache load / pixel walk
  // and discarded the result — the dominant cost of AA on image pages. The check
  // is orientation-aware and returns true when no strip is active, so the BW
  // pass and non-tiled controllers render the image exactly as before.
  if (!renderer.glyphIntersectsStrip(x, y, x + width - 1, y + height - 1)) {
    return;
  }

  if (imageFailedThisSession(imagePath)) {
    renderPlaceholder(renderer, x, y, foregroundBlack);
    return;
  }

  // Try to render from cache first
  std::string cachePath = getCachePath(imagePath);
  if (renderFromCache(renderer, cachePath, x, y, width, height)) {
    return;  // Successfully rendered from cache
  }

  if (!sourcePath.empty() && extractFn && !Storage.exists(imagePath.c_str())) {
    if (!extractFn(extractContext, sourcePath.c_str(), imagePath.c_str())) {
      LOG_ERR("IMG", "Lazy extraction failed: %s", sourcePath.c_str());
    }
  }

  // No cache - need to decode the image
  // Check if image file exists
  FsFile file;
  if (!Storage.openFileForRead("IMG", imagePath, file)) {
    LOG_ERR("IMG", "Image file not found: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y, foregroundBlack);
    return;
  }
  size_t fileSize = file.size();
  file.close();

  if (fileSize == 0) {
    LOG_ERR("IMG", "Image file is empty: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y, foregroundBlack);
    return;
  }

  RenderConfig config;
  config.x = x;
  config.y = y;
  config.maxWidth = width;
  config.maxHeight = height;
  config.useGrayscale = true;
  config.useDithering = true;
  config.performanceMode = false;
  config.useExactDimensions = true;  // Use pre-calculated dimensions to avoid rounding mismatches
  if (fullyOnScreen) {
    config.cachePath = cachePath;  // Enable caching during decode
  }

  ImageToFramebufferDecoder* decoder = ImageDecoderFactory::getDecoder(imagePath);
  if (!decoder) {
    LOG_ERR("IMG", "No decoder found for image: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y, foregroundBlack);
    return;
  }

  bool success = decoder->decodeToFramebuffer(imagePath, renderer, config);
  if (!success) {
    LOG_ERR("IMG", "Failed to decode image: %s", imagePath.c_str());
    rememberImageFailure(imagePath);
    renderPlaceholder(renderer, x, y, foregroundBlack);
    return;
  }
}

bool ImageBlock::serialize(FsFile& file) {
  return serialization::tryWriteString(file, imagePath) && serialization::tryWriteString(file, sourcePath) &&
         serialization::tryWritePod(file, width) && serialization::tryWritePod(file, height);
}

std::unique_ptr<ImageBlock> ImageBlock::deserialize(FsFile& file) {
  std::string path;
  if (!serialization::tryReadString(file, path)) {
    LOG_ERR("IMG", "Deserialization failed: could not read image path");
    return nullptr;
  }
  std::string source;
  if (!serialization::tryReadString(file, source)) {
    LOG_ERR("IMG", "Deserialization failed: could not read image source path");
    return nullptr;
  }
  int16_t w, h;
  if (!serialization::tryReadPod(file, w) || !serialization::tryReadPod(file, h)) {
    LOG_ERR("IMG", "Deserialization failed: truncated image metadata");
    return nullptr;
  }

  auto* imageBlock = new (std::nothrow) ImageBlock(std::move(path), std::move(source), w, h);
  if (!imageBlock) {
    LOG_ERR("IMG", "Deserialization failed: could not allocate ImageBlock");
    return nullptr;
  }
  return std::unique_ptr<ImageBlock>(imageBlock);
}
