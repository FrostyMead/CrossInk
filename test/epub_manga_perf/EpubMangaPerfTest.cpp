#include <GfxRenderer.h>
#include <HalStorage.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "Epub/ZipLookupCache.h"
#include "Epub/converters/DirectPixelWriter.h"
#include "Epub/converters/PixelCache.h"
#include "Epub/converters/PixelCacheBlit.h"

namespace {

int gFailures = 0;

#define CHECK(cond, msg, ...)                                                             \
  do {                                                                                    \
    if (!(cond)) {                                                                        \
      std::fprintf(stderr, "FAIL [%s:%d]: " msg "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
      ++gFailures;                                                                        \
    }                                                                                     \
  } while (0)

struct MemoryReader {
  const std::vector<uint8_t>& data;
  size_t pos = 0;
  size_t seekCalls = 0;
  size_t readCalls = 0;
  size_t bytesRead = 0;

  explicit MemoryReader(const std::vector<uint8_t>& d) : data(d) {}

  size_t size() const { return data.size(); }

  bool seek(const size_t newPos) {
    ++seekCalls;
    if (newPos > data.size()) return false;
    pos = newPos;
    return true;
  }

  bool seekCur(const int64_t delta) {
    ++seekCalls;
    const int64_t next = static_cast<int64_t>(pos) + delta;
    if (next < 0 || static_cast<size_t>(next) > data.size()) return false;
    pos = static_cast<size_t>(next);
    return true;
  }

  int read(void* dst, const size_t len) {
    ++readCalls;
    if (pos >= data.size()) return 0;
    const size_t avail = data.size() - pos;
    const size_t take = len < avail ? len : avail;
    std::memcpy(dst, data.data() + pos, take);
    pos += take;
    bytesRead += take;
    return static_cast<int>(take);
  }
};

// Build a synthetic .pxc payload (4-byte header + 2bpp packed pixels).
// Realistic manga distribution: ~65% white (3), ~17% black (0), ~10% dark gray (1), ~8% light gray (2).
std::vector<uint8_t> makeMangaPxc(const int width, const int height, const bool denseMix) {
  const int bytesPerRow = (width + 3) / 4;
  std::vector<uint8_t> out(4U + static_cast<size_t>(bytesPerRow) * static_cast<size_t>(height), 0);
  const uint16_t w16 = static_cast<uint16_t>(width);
  const uint16_t h16 = static_cast<uint16_t>(height);
  std::memcpy(out.data(), &w16, 2);
  std::memcpy(out.data() + 2, &h16, 2);

  uint32_t rng = 0x12345678U;
  auto nextRand = [&]() -> uint32_t {
    rng ^= rng << 13;
    rng ^= rng >> 17;
    rng ^= rng << 5;
    return rng;
  };

  for (int y = 0; y < height; ++y) {
    uint8_t* row = out.data() + 4U + static_cast<size_t>(y) * static_cast<size_t>(bytesPerRow);
    const bool borderRow = (y < 24 || y >= height - 24);
    for (int x = 0; x < width; ++x) {
      uint8_t v = 3;
      if (denseMix) {
        v = static_cast<uint8_t>(nextRand() & 3U);
      } else if (!borderRow && x >= 16 && x < width - 16) {
        // Panel interior with speech bubbles (solid white), ink borders (black), and halftone regions (1/2).
        const bool inBubble = (x > 60 && x < 210 && y > 80 && y < 260);
        const bool inTone = ((x / 32 + y / 48) % 5 == 0);
        if (inBubble) {
          v = ((x + y) % 19 == 0) ? 0 : 3;
        } else if (inTone) {
          const uint32_t r = nextRand() % 100U;
          v = (r < 45U) ? 1 : ((r < 85U) ? 2 : 0);
        } else {
          const uint32_t r = nextRand() % 100U;
          v = (r < 22U) ? 0 : 3;
        }
      }
      const int byteIdx = x >> 2;
      const int bitShift = 6 - (x & 3) * 2;
      row[byteIdx] |= static_cast<uint8_t>(v << bitShift);
    }
  }
  return out;
}

void referenceRenderSinglePlane(GfxRenderer& renderer, const std::vector<uint8_t>& pxc, const int imageX,
                                const int imageY, const int width, const int height, const int screenW,
                                const int screenH) {
  int clipXStart = std::max(0, -imageX);
  int clipYStart = std::max(0, -imageY);
  int clipXEnd = std::min(width, screenW - imageX);
  int clipYEnd = std::min(height, screenH - imageY);
  if (clipXStart >= clipXEnd || clipYStart >= clipYEnd) return;

  DirectPixelWriter pw;
  pw.init(renderer);
  const int bytesPerRow = (width + 3) / 4;
  for (int row = clipYStart; row < clipYEnd; ++row) {
    const uint8_t* rowBuf = pxc.data() + 4U + static_cast<size_t>(row) * static_cast<size_t>(bytesPerRow);
    pw.beginRow(imageY + row);
    for (int col = clipXStart; col < clipXEnd; ++col) {
      const uint8_t v = static_cast<uint8_t>((rowBuf[col >> 2] >> (6 - (col & 3) * 2)) & 0x03U);
      pw.writePixel(imageX + col, v);
    }
  }
}

void testBlitEquivalenceForPanel(const int dispW, const int dispH, const int dispWB) {
  const GfxRenderer::Orientation orientations[] = {
      GfxRenderer::Portrait,
      GfxRenderer::PortraitInverted,
      GfxRenderer::LandscapeCounterClockwise,
      GfxRenderer::LandscapeClockwise,
  };
  const GfxRenderer::RenderMode modes[] = {
      GfxRenderer::BW,
      GfxRenderer::GRAYSCALE_LSB,
      GfxRenderer::GRAYSCALE_MSB,
  };
  const int stripHeights[] = {40, 80, 132, 176, 264, dispH};

  struct Case {
    int imgW, imgH, x, y;
  };
  const Case cases[] = {
      {137, 193, 11, 17},    // odd dimensions + unaligned origin
      {128, 160, -13, -7},   // partially off-screen top-left
      {211, 179, 360, 410},  // partially off-screen bottom-right
      {510, 760, 9, 16},     // typical X3 portrait manga panel
  };

  for (const auto& c : cases) {
    const auto pxc = makeMangaPxc(c.imgW, c.imgH, /*denseMix=*/true);
    const int bytesPerRow = (c.imgW + 3) / 4;

    for (const auto orient : orientations) {
      const bool portrait = (orient == GfxRenderer::Portrait || orient == GfxRenderer::PortraitInverted);
      const int screenW = portrait ? dispH : dispW;
      const int screenH = portrait ? dispW : dispH;
      const int clipXStart = std::max(0, -c.x);
      const int clipYStart = std::max(0, -c.y);
      const int clipXEnd = std::min(c.imgW, screenW - c.x);
      const int clipYEnd = std::min(c.imgH, screenH - c.y);

      for (const int stripH : stripHeights) {
        for (const auto mode : modes) {
          const uint8_t initByte = (mode == GfxRenderer::BW) ? 0xFFU : 0x00U;
          std::vector<uint8_t> refPlane(static_cast<size_t>(dispH) * dispWB, initByte);
          std::vector<uint8_t> optPlane(static_cast<size_t>(dispH) * dispWB, initByte);

          for (int stripY0 = 0; stripY0 < dispH; stripY0 += stripH) {
            const int rows = std::min(stripH, dispH - stripY0);
            GfxRenderer r;
            r.displayWidth = dispW;
            r.displayHeight = dispH;
            r.displayWidthBytes = static_cast<uint16_t>(dispWB);
            r.orientation = orient;
            r.renderMode = mode;
            r.writeOriginY = stripY0;
            r.writeRows = rows;
            r.writeTarget = refPlane.data() + static_cast<size_t>(stripY0) * dispWB;
            referenceRenderSinglePlane(r, pxc, c.x, c.y, c.imgW, c.imgH, screenW, screenH);

            int rowStart = clipYStart, rowEnd = clipYEnd, colStart = clipXStart, colEnd = clipXEnd;
            if (clipXStart < clipXEnd && clipYStart < clipYEnd &&
                epub_pixel_cache::clampCachedRangeToStrip(orient, dispH, c.x, c.y, stripY0, rows, rowStart, rowEnd,
                                                          colStart, colEnd)) {
              uint8_t* dst = optPlane.data() + static_cast<size_t>(stripY0) * dispWB;
              for (int row = rowStart; row < rowEnd; ++row) {
                const uint8_t* rowBuf = pxc.data() + 4U + static_cast<size_t>(row) * bytesPerRow;
                epub_pixel_cache::blitCachedRowSinglePlane(orient, mode, dst, dispW, dispH, dispWB, stripY0, rows,
                                                           rowBuf, c.y + row, c.x, colStart, colEnd);
              }
            }
          }

          CHECK(refPlane == optPlane, "Single-plane mismatch panel=%dx%d orient=%d mode=%d stripH=%d img=%dx%d@(%d,%d)",
                dispW, dispH, static_cast<int>(orient), static_cast<int>(mode), stripH, c.imgW, c.imgH, c.x, c.y);
        }

        // Dual-plane grayscale equivalence test
        std::vector<uint8_t> refLsb(static_cast<size_t>(dispH) * dispWB, 0x00U);
        std::vector<uint8_t> refMsb(static_cast<size_t>(dispH) * dispWB, 0x00U);
        std::vector<uint8_t> optLsb(static_cast<size_t>(dispH) * dispWB, 0x00U);
        std::vector<uint8_t> optMsb(static_cast<size_t>(dispH) * dispWB, 0x00U);

        for (int stripY0 = 0; stripY0 < dispH; stripY0 += stripH) {
          const int rows = std::min(stripH, dispH - stripY0);
          GfxRenderer r;
          r.displayWidth = dispW;
          r.displayHeight = dispH;
          r.displayWidthBytes = static_cast<uint16_t>(dispWB);
          r.orientation = orient;
          r.writeOriginY = stripY0;
          r.writeRows = rows;

          r.renderMode = GfxRenderer::GRAYSCALE_LSB;
          r.writeTarget = refLsb.data() + static_cast<size_t>(stripY0) * dispWB;
          referenceRenderSinglePlane(r, pxc, c.x, c.y, c.imgW, c.imgH, screenW, screenH);

          r.renderMode = GfxRenderer::GRAYSCALE_MSB;
          r.writeTarget = refMsb.data() + static_cast<size_t>(stripY0) * dispWB;
          referenceRenderSinglePlane(r, pxc, c.x, c.y, c.imgW, c.imgH, screenW, screenH);

          int rowStart = clipYStart, rowEnd = clipYEnd, colStart = clipXStart, colEnd = clipXEnd;
          if (clipXStart < clipXEnd && clipYStart < clipYEnd &&
              epub_pixel_cache::clampCachedRangeToStrip(orient, dispH, c.x, c.y, stripY0, rows, rowStart, rowEnd,
                                                        colStart, colEnd)) {
            uint8_t* dstLsb = optLsb.data() + static_cast<size_t>(stripY0) * dispWB;
            uint8_t* dstMsb = optMsb.data() + static_cast<size_t>(stripY0) * dispWB;
            for (int row = rowStart; row < rowEnd; ++row) {
              const uint8_t* rowBuf = pxc.data() + 4U + static_cast<size_t>(row) * bytesPerRow;
              epub_pixel_cache::blitCachedRowDualGrayscale(orient, dstLsb, dstMsb, dispW, dispH, dispWB, stripY0, rows,
                                                           rowBuf, c.y + row, c.x, colStart, colEnd);
            }
          }
        }

        CHECK(refLsb == optLsb, "Dual-plane LSB mismatch panel=%dx%d orient=%d stripH=%d", dispW, dispH,
              static_cast<int>(orient), stripH);
        CHECK(refMsb == optMsb, "Dual-plane MSB mismatch panel=%dx%d orient=%d stripH=%d", dispW, dispH,
              static_cast<int>(orient), stripH);
      }
    }
  }
}

void testPixelCacheBatching() {
  const int w = 510;
  const int h = 760;
  const int ox = 9;
  const int oy = 16;

  // Baseline: advanceTo on every row (simulating old PNG path).
  gMockStorageStats.reset();
  {
    PixelCache legacy;
    CHECK(legacy.begin("/legacy.pxc", w, h, ox, oy, 1), "legacy PixelCache::begin");
    for (int y = 0; y < h; ++y) {
      if (y >= 400 && y < 405) continue;  // exercise gap handling
      CHECK(legacy.advanceTo(y), "legacy advanceTo");
      DirectCacheWriter cw;
      cw.init(legacy.buffer, legacy.bytesPerRow, legacy.bandRows, legacy.originX);
      cw.beginRow(oy + y, oy + legacy.bandStart);
      for (int x = 0; x < w; ++x) {
        cw.writePixel(ox + x, static_cast<uint8_t>((x + y * 3) & 3));
      }
    }
    CHECK(legacy.finalize(), "legacy finalize");
  }
  const size_t legacyWrites = gMockStorageStats.writeCalls;

  // Optimized: ensureRange batching up to bandRows (16 rows per write).
  gMockStorageStats.reset();
  {
    PixelCache batched;
    CHECK(batched.begin("/batched.pxc", w, h, ox, oy, 1), "batched PixelCache::begin");
    for (int y = 0; y < h; ++y) {
      if (y >= 400 && y < 405) continue;  // same gap
      CHECK(batched.ensureRange(y, y + 1), "batched ensureRange");
      DirectCacheWriter cw;
      cw.init(batched.buffer, batched.bytesPerRow, batched.bandRows, batched.originX);
      cw.beginRow(oy + y, oy + batched.bandStart);
      for (int x = 0; x < w; ++x) {
        cw.writePixel(ox + x, static_cast<uint8_t>((x + y * 3) & 3));
      }
    }
    CHECK(batched.finalize(), "batched finalize");
  }
  const size_t batchedWrites = gMockStorageStats.writeCalls;

  CHECK(gMockFiles["/legacy.pxc"] == gMockFiles["/batched.pxc"], "Batched .pxc must match legacy byte-for-byte");
  CHECK(batchedWrites * 10 < legacyWrites, "Batched writes (%zu) should be >10x fewer than legacy (%zu)", batchedWrites,
        legacyWrites);
  std::printf("[TEST] PixelCache batching: PASS (writes %zu -> %zu, %.1fx reduction, byte-exact)\n", legacyWrites,
              batchedWrites, static_cast<double>(legacyWrites) / static_cast<double>(batchedWrites));
}

struct SyntheticZipEntry {
  std::string name;
  uint16_t method;
  std::vector<uint8_t> payload;
  uint32_t localHeaderOffset = 0;
  uint32_t dataOffset = 0;
};

void appendLe16(std::vector<uint8_t>& out, const uint16_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFFU));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
}

void appendLe32(std::vector<uint8_t>& out, const uint32_t v) {
  out.push_back(static_cast<uint8_t>(v & 0xFFU));
  out.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
  out.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
  out.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
}

std::vector<uint8_t> buildSyntheticMangaZip(std::vector<SyntheticZipEntry>& entries) {
  std::vector<uint8_t> zip;
  zip.reserve(256 * 1024);

  auto addEntry = [&](const std::string& name, const uint16_t method, std::vector<uint8_t> payload) {
    SyntheticZipEntry e;
    e.name = name;
    e.method = method;
    e.payload = std::move(payload);
    e.localHeaderOffset = static_cast<uint32_t>(zip.size());
    appendLe32(zip, 0x04034b50U);
    appendLe16(zip, 20);
    appendLe16(zip, 0);
    appendLe16(zip, method);
    appendLe16(zip, 0);
    appendLe16(zip, 0);
    appendLe32(zip, 0);
    appendLe32(zip, static_cast<uint32_t>(e.payload.size()));
    appendLe32(zip, static_cast<uint32_t>(e.payload.size()));
    appendLe16(zip, static_cast<uint16_t>(name.size()));
    appendLe16(zip, 0);  // extra len
    zip.insert(zip.end(), name.begin(), name.end());
    e.dataOffset = static_cast<uint32_t>(zip.size());
    zip.insert(zip.end(), e.payload.begin(), e.payload.end());
    entries.push_back(std::move(e));
  };

  addEntry("mimetype", 0, {'a', 'p', 'p'});
  addEntry("META-INF/container.xml", 8, {'<', 'c', '>'});
  addEntry("OEBPS/styles.css", 8, {'b', 'o', 'd', 'y'});

  // 520 stored PNG panels (mirrors createMangaEpubBlob order: images first, then sections!)
  for (int i = 1; i <= 520; ++i) {
    char name[64];
    std::snprintf(name, sizeof(name), "OEBPS/images/panel-%05d.png", i);
    std::vector<uint8_t> fakePng(32, static_cast<uint8_t>(i & 0xFF));
    addEntry(name, 0, std::move(fakePng));
  }
  // 65 sections (8 panels per section)
  for (int s = 1; s <= 65; ++s) {
    char name[64];
    std::snprintf(name, sizeof(name), "OEBPS/pages/section-%05d.xhtml", s);
    std::vector<uint8_t> fakeXhtml(64, static_cast<uint8_t>(s & 0xFF));
    addEntry(name, 8, std::move(fakeXhtml));
  }
  addEntry("OEBPS/nav.xhtml", 8, {'n'});
  addEntry("OEBPS/toc.ncx", 8, {'t'});
  addEntry("OEBPS/content.opf", 8, {'o'});

  const uint32_t cdStart = static_cast<uint32_t>(zip.size());
  for (const auto& e : entries) {
    appendLe32(zip, 0x02014b50U);
    appendLe16(zip, 20);
    appendLe16(zip, 20);
    appendLe16(zip, 0);
    appendLe16(zip, e.method);
    appendLe16(zip, 0);
    appendLe16(zip, 0);
    appendLe32(zip, 0);
    appendLe32(zip, static_cast<uint32_t>(e.payload.size()));
    appendLe32(zip, static_cast<uint32_t>(e.payload.size()));
    appendLe16(zip, static_cast<uint16_t>(e.name.size()));
    appendLe16(zip, 0);
    appendLe16(zip, 0);
    appendLe16(zip, 0);
    appendLe16(zip, 0);
    appendLe32(zip, 0);
    appendLe32(zip, e.localHeaderOffset);
    zip.insert(zip.end(), e.name.begin(), e.name.end());
  }
  const uint32_t cdSize = static_cast<uint32_t>(zip.size()) - cdStart;

  // EOCD
  appendLe32(zip, 0x06054b50U);
  appendLe16(zip, 0);
  appendLe16(zip, 0);
  appendLe16(zip, static_cast<uint16_t>(entries.size()));
  appendLe16(zip, static_cast<uint16_t>(entries.size()));
  appendLe32(zip, cdSize);
  appendLe32(zip, cdStart);
  appendLe16(zip, 0);
  return zip;
}

// Reproduces the legacy unbuffered ZipFile(filepath) lookup (re-reads EOCD and
// linearly scans CD from entry 0 with per-field read/seekCur calls).
bool legacyZipLookup(MemoryReader& reader, const std::string& target, uint32_t& outDataOffset) {
  const size_t fileSize = reader.size();
  const size_t scanRange = std::min<size_t>(fileSize, 1024);
  std::vector<uint8_t> eocdBuf(scanRange);
  if (!reader.seek(fileSize - scanRange) || reader.read(eocdBuf.data(), scanRange) != static_cast<int>(scanRange)) {
    return false;
  }
  int foundOffset = -1;
  for (int i = static_cast<int>(scanRange) - 22; i >= 0; --i) {
    if (epub_zip::readLe32(eocdBuf.data() + i) == 0x06054b50U) {
      foundOffset = i;
      break;
    }
  }
  if (foundOffset < 0) return false;
  const uint32_t cdOffset = epub_zip::readLe32(eocdBuf.data() + foundOffset + 16);
  reader.seek(cdOffset);

  char itemName[256];
  while (true) {
    uint32_t sig = 0;
    if (reader.read(&sig, 4) != 4 || sig != 0x02014b50U) break;
    reader.seekCur(6);
    uint16_t method = 0;
    reader.read(&method, 2);
    reader.seekCur(8);
    uint32_t compSize = 0, uncompSize = 0;
    reader.read(&compSize, 4);
    reader.read(&uncompSize, 4);
    uint16_t nameLen = 0, m = 0, k = 0;
    reader.read(&nameLen, 2);
    reader.read(&m, 2);
    reader.read(&k, 2);
    reader.seekCur(8);
    uint32_t localOffset = 0;
    reader.read(&localOffset, 4);
    if (nameLen < sizeof(itemName)) {
      reader.read(itemName, nameLen);
      itemName[nameLen] = '\0';
      if (target.size() == nameLen && std::memcmp(itemName, target.data(), nameLen) == 0) {
        uint8_t lh[30];
        reader.seek(localOffset);
        reader.read(lh, 30);
        const uint16_t lhName = epub_zip::readLe16(lh + 26);
        const uint16_t lhExtra = epub_zip::readLe16(lh + 28);
        outDataOffset = localOffset + 30 + lhName + lhExtra;
        return true;
      }
    } else {
      reader.seekCur(nameLen);
    }
    reader.seekCur(m + k);
  }
  return false;
}

void testZipLookupCache() {
  std::vector<SyntheticZipEntry> entries;
  const auto zip = buildSyntheticMangaZip(entries);
  epub_zip::ZipLookupCache cache;
  MemoryReader reader(zip);

  // Check section 50 (panels 393..400), then backward jump to section 1, then missing file.
  const int indicesToTest[] = {520 + 50, 3 + 392, 3 + 393, 3 + 394, 3 + 395, 3 + 396, 3 + 397, 3 + 398,
                               3 + 399,  3 + 392, 3 + 399, 3 + 0,   3 + 1,   520 + 1, 3 + 519};
  for (const int idx : indicesToTest) {
    const auto& expect = entries[idx];
    epub_zip::CachedEntry got;
    uint32_t dataOffset = 0;
    CHECK(cache.lookup(reader, expect.name.data(), expect.name.size(), got, dataOffset), "ZipLookupCache hit %s",
          expect.name.c_str());
    CHECK(got.localHeaderOffset == expect.localHeaderOffset, "localHeaderOffset mismatch for %s", expect.name.c_str());
    CHECK(dataOffset == expect.dataOffset, "dataOffset mismatch for %s", expect.name.c_str());
    CHECK(got.method == expect.method, "method mismatch for %s", expect.name.c_str());
    CHECK(got.uncompressedSize == expect.payload.size(), "size mismatch for %s", expect.name.c_str());
  }

  epub_zip::CachedEntry missing;
  uint32_t missingOff = 0;
  const char* missingName = "OEBPS/images/does-not-exist.png";
  CHECK(!cache.lookup(reader, missingName, std::strlen(missingName), missing, missingOff),
        "Missing ZIP entry should return false");
  std::printf("[TEST] ZipLookupCache correctness (%zu entries): PASS\n", entries.size());
}

void runBenchmarks() {
  using Clock = std::chrono::steady_clock;
  const int dispW = 792;
  const int dispH = 528;
  const int dispWB = 99;
  const int imgW = 510;
  const int imgH = 760;
  const int imgX = 9;
  const int imgY = 16;
  const auto pxc = makeMangaPxc(imgW, imgH, /*denseMix=*/false);
  const int bytesPerRow = (imgW + 3) / 4;
  constexpr int ITERS = 40;

  std::printf("\n=== BENCHMARKS (X3 792x528, realistic 510x760 guided manga panel, %d iters) ===\n", ITERS);

  // Benchmark 1: Portrait cached manga page turn (CPU + simulated SD read bytes/opens)
  {
    std::vector<uint8_t> fb(static_cast<size_t>(dispH) * dispWB, 0xFFU);
    std::vector<uint8_t> stripA(80U * dispWB, 0x00U);
    size_t baseOpens = 0, baseBytesRead = 0, basePixels = 0;
    const auto t0 = Clock::now();
    for (int it = 0; it < ITERS; ++it) {
      // Legacy: 2x BW (before + after blank) + 14x unclamped strips (7 LSB + 7 MSB)
      for (int bwPass = 0; bwPass < 2; ++bwPass) {
        baseOpens++;
        baseBytesRead += pxc.size() - 4;
        basePixels += static_cast<size_t>(imgW) * imgH;
        GfxRenderer r;
        r.displayWidth = dispW;
        r.displayHeight = dispH;
        r.displayWidthBytes = dispWB;
        r.orientation = GfxRenderer::Portrait;
        r.renderMode = GfxRenderer::BW;
        r.writeOriginY = 0;
        r.writeRows = dispH;
        r.writeTarget = fb.data();
        referenceRenderSinglePlane(r, pxc, imgX, imgY, imgW, imgH, dispH, dispW);
      }
      for (const auto mode : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
        for (int y = 0; y < dispH; y += 80) {
          const int rows = std::min(80, dispH - y);
          std::memset(stripA.data(), 0, static_cast<size_t>(rows) * dispWB);
          baseOpens++;
          baseBytesRead += pxc.size() - 4;
          basePixels += static_cast<size_t>(imgW) * imgH;
          GfxRenderer r;
          r.displayWidth = dispW;
          r.displayHeight = dispH;
          r.displayWidthBytes = dispWB;
          r.orientation = GfxRenderer::Portrait;
          r.renderMode = mode;
          r.writeOriginY = y;
          r.writeRows = rows;
          r.writeTarget = stripA.data();
          referenceRenderSinglePlane(r, pxc, imgX, imgY, imgW, imgH, dispH, dispW);
        }
      }
    }
    const double baseMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / ITERS;

    auto runPortraitOpt = [&](const int stripH, const char* label) {
      std::vector<uint8_t> lsb(static_cast<size_t>(stripH) * dispWB, 0x00U);
      std::vector<uint8_t> msb(static_cast<size_t>(stripH) * dispWB, 0x00U);
      size_t opens = 0, bytesRead = 0, pixels = 0;
      const auto ts = Clock::now();
      for (int it = 0; it < ITERS; ++it) {
        // 1x BW (post-blank only)
        opens++;
        bytesRead += pxc.size() - 4;
        pixels += static_cast<size_t>(imgW) * imgH;
        for (int row = 0; row < imgH; ++row) {
          epub_pixel_cache::blitCachedRowSinglePlane(
              GfxRenderer::Portrait, GfxRenderer::BW, fb.data(), dispW, dispH, dispWB, 0, dispH,
              pxc.data() + 4U + static_cast<size_t>(row) * bytesPerRow, imgY + row, imgX, 0, imgW);
        }
        // 1x file open for dual-plane grayscale across strips
        opens++;
        for (int y = 0; y < dispH; y += stripH) {
          const int rows = std::min(stripH, dispH - y);
          std::memset(lsb.data(), 0, static_cast<size_t>(rows) * dispWB);
          std::memset(msb.data(), 0, static_cast<size_t>(rows) * dispWB);
          int r0 = 0, r1 = imgH, c0 = 0, c1 = imgW;
          if (epub_pixel_cache::clampCachedRangeToStrip(GfxRenderer::Portrait, dispH, imgX, imgY, y, rows, r0, r1, c0,
                                                        c1)) {
            bytesRead += static_cast<size_t>(r1 - r0) * bytesPerRow;
            pixels += static_cast<size_t>(r1 - r0) * static_cast<size_t>(c1 - c0);
            for (int row = r0; row < r1; ++row) {
              epub_pixel_cache::blitCachedRowDualGrayscale(
                  GfxRenderer::Portrait, lsb.data(), msb.data(), dispW, dispH, dispWB, y, rows,
                  pxc.data() + 4U + static_cast<size_t>(row) * bytesPerRow, imgY + row, imgX, c0, c1);
            }
          }
        }
      }
      const double optMs = std::chrono::duration<double, std::milli>(Clock::now() - ts).count() / ITERS;
      const double cpuReduction = (1.0 - optMs / baseMs) * 100.0;
      const double sdReduction = (1.0 - static_cast<double>(bytesRead) / static_cast<double>(baseBytesRead)) * 100.0;
      std::printf(
          "  Portrait %-14s: CPU %.3f ms -> %.3f ms (%.1f%% less time, %.1fx) | opens %zu -> %zu | SD read %.0f KB -> "
          "%.0f KB (-%.1f%%) | pixels %.2fM -> %.2fM\n",
          label, baseMs, optMs, cpuReduction, baseMs / optMs, baseOpens / ITERS, opens / ITERS,
          static_cast<double>(baseBytesRead / ITERS) / 1024.0, static_cast<double>(bytesRead / ITERS) / 1024.0,
          sdReduction, static_cast<double>(basePixels / ITERS) / 1e6, static_cast<double>(pixels / ITERS) / 1e6);
    };

    runPortraitOpt(264, "2-strip (C3)");
    runPortraitOpt(176, "3-strip (C3)");
    runPortraitOpt(80, "7-strip (min)");
    runPortraitOpt(528, "1-strip (S3)");
  }

  // Benchmark 2: Landscape cached manga page turn (760x500 panel)
  {
    const int lImgW = 760, lImgH = 500, lImgX = 16, lImgY = 14;
    const auto lPxc = makeMangaPxc(lImgW, lImgH, /*denseMix=*/false);
    const int lBpr = (lImgW + 3) / 4;
    std::vector<uint8_t> fb(static_cast<size_t>(dispH) * dispWB, 0xFFU);
    std::vector<uint8_t> lsb(80U * dispWB, 0x00U);
    std::vector<uint8_t> msb(80U * dispWB, 0x00U);

    size_t baseOpens = 0, baseBytesRead = 0;
    const auto t0 = Clock::now();
    for (int it = 0; it < ITERS; ++it) {
      for (int bw = 0; bw < 2; ++bw) {
        baseOpens++;
        baseBytesRead += lPxc.size() - 4;
        GfxRenderer r;
        r.displayWidth = dispW;
        r.displayHeight = dispH;
        r.displayWidthBytes = dispWB;
        r.orientation = GfxRenderer::LandscapeCounterClockwise;
        r.renderMode = GfxRenderer::BW;
        r.writeOriginY = 0;
        r.writeRows = dispH;
        r.writeTarget = fb.data();
        referenceRenderSinglePlane(r, lPxc, lImgX, lImgY, lImgW, lImgH, dispW, dispH);
      }
      for (const auto mode : {GfxRenderer::GRAYSCALE_LSB, GfxRenderer::GRAYSCALE_MSB}) {
        for (int y = 0; y < dispH; y += 80) {
          const int rows = std::min(80, dispH - y);
          int r0 = 0, r1 = lImgH, c0 = 0, c1 = lImgW;
          if (!epub_pixel_cache::clampCachedRangeToStrip(GfxRenderer::LandscapeCounterClockwise, dispH, lImgX, lImgY, y,
                                                         rows, r0, r1, c0, c1))
            continue;
          baseOpens++;
          baseBytesRead += static_cast<size_t>(r1 - r0) * lBpr;
          GfxRenderer r;
          r.displayWidth = dispW;
          r.displayHeight = dispH;
          r.displayWidthBytes = dispWB;
          r.orientation = GfxRenderer::LandscapeCounterClockwise;
          r.renderMode = mode;
          r.writeOriginY = y;
          r.writeRows = rows;
          r.writeTarget = lsb.data();
          DirectPixelWriter pw;
          pw.init(r);
          for (int row = r0; row < r1; ++row) {
            const uint8_t* rb = lPxc.data() + 4U + static_cast<size_t>(row) * lBpr;
            pw.beginRow(lImgY + row);
            for (int col = c0; col < c1; ++col) {
              pw.writePixel(lImgX + col, static_cast<uint8_t>((rb[col >> 2] >> (6 - (col & 3) * 2)) & 0x03U));
            }
          }
        }
      }
    }
    const double baseMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / ITERS;

    size_t optOpens = 0, optBytesRead = 0;
    const auto t1 = Clock::now();
    for (int it = 0; it < ITERS; ++it) {
      optOpens++;
      optBytesRead += lPxc.size() - 4;
      for (int row = 0; row < lImgH; ++row) {
        epub_pixel_cache::blitCachedRowSinglePlane(
            GfxRenderer::LandscapeCounterClockwise, GfxRenderer::BW, fb.data(), dispW, dispH, dispWB, 0, dispH,
            lPxc.data() + 4U + static_cast<size_t>(row) * lBpr, lImgY + row, lImgX, 0, lImgW);
      }
      optOpens++;
      for (int y = 0; y < dispH; y += 80) {
        const int rows = std::min(80, dispH - y);
        std::memset(lsb.data(), 0, static_cast<size_t>(rows) * dispWB);
        std::memset(msb.data(), 0, static_cast<size_t>(rows) * dispWB);
        int r0 = 0, r1 = lImgH, c0 = 0, c1 = lImgW;
        if (epub_pixel_cache::clampCachedRangeToStrip(GfxRenderer::LandscapeCounterClockwise, dispH, lImgX, lImgY, y,
                                                      rows, r0, r1, c0, c1)) {
          optBytesRead += static_cast<size_t>(r1 - r0) * lBpr;
          for (int row = r0; row < r1; ++row) {
            epub_pixel_cache::blitCachedRowDualGrayscale(
                GfxRenderer::LandscapeCounterClockwise, lsb.data(), msb.data(), dispW, dispH, dispWB, y, rows,
                lPxc.data() + 4U + static_cast<size_t>(row) * lBpr, lImgY + row, lImgX, c0, c1);
          }
        }
      }
    }
    const double optMs = std::chrono::duration<double, std::milli>(Clock::now() - t1).count() / ITERS;
    std::printf(
        "  Landscape 7-strip      : CPU %.3f ms -> %.3f ms (%.1f%% less time, %.1fx) | opens %zu -> %zu | SD read %.0f "
        "KB "
        "-> "
        "%.0f KB (-%.1f%%)\n",
        baseMs, optMs, (1.0 - optMs / baseMs) * 100.0, baseMs / optMs, baseOpens / ITERS, optOpens / ITERS,
        static_cast<double>(baseBytesRead / ITERS) / 1024.0, static_cast<double>(optBytesRead / ITERS) / 1024.0,
        (1.0 - static_cast<double>(optBytesRead) / static_cast<double>(baseBytesRead)) * 100.0);
  }

  // Benchmark 3: Section transition + 8 panel extractions in 600-entry guided manga EPUB (section 40..45)
  {
    std::vector<SyntheticZipEntry> entries;
    const auto zip = buildSyntheticMangaZip(entries);
    std::vector<std::string> sectionWork;
    // Simulate crossing 5 consecutive 8-panel sections (sections 40..44 = panels 313..352):
    // each section does: 1 XHTML lookup + 8 panel ImageDimsProbe lookups + 8 panel extractions.
    for (int sec = 40; sec < 45; ++sec) {
      char buf[64];
      std::snprintf(buf, sizeof(buf), "OEBPS/pages/section-%05d.xhtml", sec);
      sectionWork.emplace_back(buf);
      const int firstPanel = (sec - 1) * 8 + 1;
      for (int p = firstPanel; p < firstPanel + 8; ++p) {
        std::snprintf(buf, sizeof(buf), "OEBPS/images/panel-%05d.png", p);
        sectionWork.emplace_back(buf);
      }
      for (int p = firstPanel; p < firstPanel + 8; ++p) {
        std::snprintf(buf, sizeof(buf), "OEBPS/images/panel-%05d.png", p);
        sectionWork.emplace_back(buf);
      }
    }

    MemoryReader legacyReader(zip);
    uint32_t sink = 0;
    const auto t0 = Clock::now();
    for (int it = 0; it < 20; ++it) {
      for (const auto& name : sectionWork) {
        uint32_t off = 0;
        legacyZipLookup(legacyReader, name, off);
        sink ^= off;
      }
    }
    const double baseMs = std::chrono::duration<double, std::milli>(Clock::now() - t0).count() / 20.0;

    MemoryReader optReader(zip);
    const auto t1 = Clock::now();
    for (int it = 0; it < 20; ++it) {
      epub_zip::ZipLookupCache cache;
      for (const auto& name : sectionWork) {
        epub_zip::CachedEntry e;
        uint32_t off = 0;
        cache.lookup(optReader, name.data(), name.size(), e, off);
        sink ^= off;
      }
    }
    const double optMs = std::chrono::duration<double, std::milli>(Clock::now() - t1).count() / 20.0;
    (void)sink;

    const size_t baseOps = (legacyReader.readCalls + legacyReader.seekCalls) / 20;
    const size_t optOps = (optReader.readCalls + optReader.seekCalls) / 20;
    const double baseKB = static_cast<double>(legacyReader.bytesRead / 20) / 1024.0;
    const double optKB = static_cast<double>(optReader.bytesRead / 20) / 1024.0;
    std::printf(
        "  Section x5 (85 lookups): CPU %.3f ms -> %.3f ms (%.1f%% less time, %.1fx) | SD read+seek ops %zu -> %zu "
        "(-%.1f%%) | CD bytes %.1f KB -> %.1f KB (-%.1f%%)\n",
        baseMs, optMs, (1.0 - optMs / baseMs) * 100.0, baseMs / optMs, baseOps, optOps,
        (1.0 - static_cast<double>(optOps) / static_cast<double>(baseOps)) * 100.0, baseKB, optKB,
        (1.0 - optKB / baseKB) * 100.0);
  }
}

}  // namespace

int main(int argc, char** argv) {
  testBlitEquivalenceForPanel(792, 528, 99);  // Xteink X3
  std::printf("[TEST] PixelCacheBlit equivalence (X3 792x528, 4 orientations x 3 modes x 6 strip sizes): %s\n",
              gFailures == 0 ? "PASS" : "FAIL");
  testBlitEquivalenceForPanel(800, 480, 100);  // Xteink X4
  std::printf("[TEST] PixelCacheBlit equivalence (X4 800x480, 4 orientations x 3 modes x 6 strip sizes): %s\n",
              gFailures == 0 ? "PASS" : "FAIL");
  testPixelCacheBatching();
  testZipLookupCache();
  if (argc > 1 && std::strcmp(argv[1], "--benchmark") == 0) runBenchmarks();
  if (gFailures > 0) {
    std::fprintf(stderr, "FAILED with %d errors\n", gFailures);
    return 1;
  }
  std::printf("\nALL TESTS PASSED.\n");
  return 0;
}
