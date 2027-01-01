#pragma once

#include <Memory.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>

namespace epub_zip {

constexpr uint16_t ZIP_METHOD_STORED = 0;
constexpr uint16_t ZIP_METHOD_DEFLATED = 8;
constexpr uint32_t ZIP_LOCAL_HEADER_SIG = 0x04034b50U;
constexpr uint32_t ZIP_CENTRAL_DIR_SIG = 0x02014b50U;
constexpr uint32_t ZIP_EOCD_SIG = 0x06054b50U;

struct CachedEntry {
  uint64_t hash = 0;
  uint16_t nameLen = 0;
  uint16_t method = 0;
  uint32_t compressedSize = 0;
  uint32_t uncompressedSize = 0;
  uint32_t localHeaderOffset = 0;
  bool valid = false;
};

inline uint64_t fnvHash64(const char* data, const size_t len) {
  uint64_t hash = 14695981039346656037ULL;
  for (size_t i = 0; i < len; ++i) {
    hash ^= static_cast<uint8_t>(data[i]);
    hash *= 1099511628211ULL;
  }
  return hash;
}

inline uint16_t readLe16(const uint8_t* p) {
  return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8));
}

inline uint32_t readLe32(const uint8_t* p) {
  return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) | (static_cast<uint32_t>(p[2]) << 16) |
         (static_cast<uint32_t>(p[3]) << 24);
}

// Lightweight ZIP central-directory cursor and 16-entry ring
// cache for EPUB item lookups. Holds no open file handles between calls so it
// complies with SdFat's single-open-reader constraint on hardware.
//
// In multi-hundred-entry guided manga EPUBs, probing 8 panels during a section
// build and extracting them on render would otherwise re-scan the entire ZIP
// central directory from entry 0 with ~13 unbuffered file reads per entry.
// Here, sequential entries resolve in O(1) via the cursor and repeated accesses
// resolve in a single local-header read that verifies the exact filename.
class ZipLookupCache {
 public:
  static constexpr size_t CACHE_SLOTS = 16;

  void reset() {
    centralDirOffset_ = 0;
    centralDirEnd_ = 0;
    centralDirCursor_ = 0;
    hasDetails_ = false;
    nextSlot_ = 0;
    for (auto& slot : entries_) {
      slot = CachedEntry{};
    }
  }

  template <typename Reader>
  bool lookup(Reader& reader, const char* path, const size_t pathLen, CachedEntry& outEntry, uint32_t& outDataOffset) {
    if (!path || pathLen == 0 || pathLen > 255) {
      return false;
    }
    if (!ensureZipDetails(reader)) {
      return false;
    }

    const uint64_t hash = fnvHash64(path, pathLen);

    // 1. Check the 16-entry ring cache and verify exact filename against the local header.
    for (const auto& slot : entries_) {
      if (slot.valid && slot.hash == hash && slot.nameLen == pathLen) {
        uint32_t dataOffset = 0;
        if (verifyLocalHeader(reader, slot.localHeaderOffset, path, pathLen, dataOffset)) {
          outEntry = slot;
          outDataOffset = dataOffset;
          return true;
        }
      }
    }

    // 2. Buffered Central Directory scan starting at the sequential cursor,
    // wrapping once to centralDirOffset_.
    if (!scanCentralDirectory(reader, path, pathLen, hash, outEntry)) {
      return false;
    }

    if (!verifyLocalHeader(reader, outEntry.localHeaderOffset, path, pathLen, outDataOffset)) {
      return false;
    }

    remember(outEntry);
    return true;
  }

 private:
  static constexpr size_t MAX_EOCD_SCAN = 1024;
  static constexpr size_t EOCD_MIN_SIZE = 22;
  static constexpr size_t LOCAL_HEADER_SIZE = 30;
  static constexpr size_t CD_HEADER_SIZE = 46;
  static constexpr size_t CD_CHUNK_SIZE = 1024;
  static constexpr size_t CD_FALLBACK_CHUNK_SIZE = 256;

  uint32_t centralDirOffset_ = 0;
  uint32_t centralDirEnd_ = 0;
  uint32_t centralDirCursor_ = 0;
  bool hasDetails_ = false;
  uint8_t nextSlot_ = 0;
  CachedEntry entries_[CACHE_SLOTS]{};

  template <typename Reader>
  static size_t readChunk(Reader& reader, uint8_t* dst, const size_t len) {
    const auto n = reader.read(dst, len);
    return n > 0 ? static_cast<size_t>(n) : 0;
  }

  void remember(const CachedEntry& entry) {
    for (auto& slot : entries_) {
      if (slot.valid && slot.localHeaderOffset == entry.localHeaderOffset) {
        slot = entry;
        return;
      }
    }
    entries_[nextSlot_] = entry;
    nextSlot_ = static_cast<uint8_t>((nextSlot_ + 1U) % CACHE_SLOTS);
  }

  template <typename Reader>
  bool ensureZipDetails(Reader& reader) {
    if (hasDetails_) {
      return true;
    }

    const size_t fileSize = reader.size();
    if (fileSize < EOCD_MIN_SIZE) {
      return false;
    }

    // Scan backwards from EOF in overlapping 256-byte slices (zero heap alloc;
    // standard EPUBs have empty ZIP comments so the very first read succeeds).
    const size_t maxScan = std::min(fileSize, MAX_EOCD_SCAN);
    const size_t minOffset = fileSize - maxScan;
    uint8_t window[256];
    size_t windowEnd = fileSize;

    while (windowEnd > minOffset) {
      const size_t windowStart = (windowEnd - minOffset > sizeof(window)) ? (windowEnd - sizeof(window)) : minOffset;
      const size_t toRead = windowEnd - windowStart;
      if (!reader.seek(static_cast<uint32_t>(windowStart)) || readChunk(reader, window, toRead) != toRead) {
        return false;
      }
      if (toRead >= EOCD_MIN_SIZE) {
        for (int i = static_cast<int>(toRead - EOCD_MIN_SIZE); i >= 0; --i) {
          if (readLe32(window + i) == ZIP_EOCD_SIG) {
            const uint32_t cdSize = readLe32(window + i + 12);
            const uint32_t cdOffset = readLe32(window + i + 16);
            // Guard against ZIP64 sentinels or out-of-bounds central directories.
            if (cdSize == 0xFFFFFFFFU || cdOffset == 0xFFFFFFFFU || cdOffset >= fileSize) {
              return false;
            }
            centralDirOffset_ = cdOffset;
            const uint64_t end64 = static_cast<uint64_t>(cdOffset) + static_cast<uint64_t>(cdSize);
            centralDirEnd_ = (end64 <= fileSize) ? static_cast<uint32_t>(end64) : static_cast<uint32_t>(fileSize);
            centralDirCursor_ = cdOffset;
            hasDetails_ = true;
            return true;
          }
        }
      }
      if (windowStart == minOffset) {
        break;
      }
      // Overlap by EOCD_MIN_SIZE - 1 so a signature straddling a boundary is never missed.
      windowEnd = windowStart + (EOCD_MIN_SIZE - 1);
    }

    return false;
  }

  template <typename Reader>
  static bool verifyLocalHeader(Reader& reader, const uint32_t localHeaderOffset, const char* path,
                                const size_t pathLen, uint32_t& outDataOffset) {
    // Read the 30-byte local header and filename in a single SD read for typical paths.
    uint8_t combined[256];
    if (LOCAL_HEADER_SIZE + pathLen <= sizeof(combined)) {
      const size_t total = LOCAL_HEADER_SIZE + pathLen;
      if (!reader.seek(localHeaderOffset) || readChunk(reader, combined, total) != total) {
        return false;
      }
      if (readLe32(combined) != ZIP_LOCAL_HEADER_SIG) {
        return false;
      }
      const uint16_t lhNameLen = readLe16(combined + 26);
      const uint16_t lhExtraLen = readLe16(combined + 28);
      if (lhNameLen != pathLen || std::memcmp(combined + LOCAL_HEADER_SIZE, path, pathLen) != 0) {
        return false;
      }
      outDataOffset = localHeaderOffset + LOCAL_HEADER_SIZE + lhNameLen + lhExtraLen;
      return true;
    }

    if (!reader.seek(localHeaderOffset) || readChunk(reader, combined, LOCAL_HEADER_SIZE) != LOCAL_HEADER_SIZE) {
      return false;
    }
    if (readLe32(combined) != ZIP_LOCAL_HEADER_SIG) {
      return false;
    }
    const uint16_t lhNameLen = readLe16(combined + 26);
    const uint16_t lhExtraLen = readLe16(combined + 28);
    if (lhNameLen != pathLen) {
      return false;
    }
    if (readChunk(reader, combined, pathLen) != pathLen || std::memcmp(combined, path, pathLen) != 0) {
      return false;
    }

    outDataOffset = localHeaderOffset + LOCAL_HEADER_SIZE + lhNameLen + lhExtraLen;
    return true;
  }

  template <typename Reader>
  bool scanCentralDirectory(Reader& reader, const char* path, const size_t pathLen, const uint64_t hash,
                            CachedEntry& outEntry) {
    // Prefer a transient 1 KB chunk buffer; fall back to a 256-byte stack buffer if fragmented.
    auto heapBuf = makeUniqueNoThrow<uint8_t[]>(CD_CHUNK_SIZE);
    uint8_t stackBuf[CD_FALLBACK_CHUNK_SIZE];
    uint8_t* const buf = heapBuf ? heapBuf.get() : stackBuf;
    const size_t bufCap = heapBuf ? CD_CHUNK_SIZE : sizeof(stackBuf);

    const uint32_t startCursor = (centralDirCursor_ >= centralDirOffset_ && centralDirCursor_ < centralDirEnd_)
                                     ? centralDirCursor_
                                     : centralDirOffset_;

    auto scanRange = [&](uint32_t pos, const uint32_t limit) -> bool {
      uint32_t bufFilePos = 0;
      size_t bufLen = 0;

      auto ensureBuffered = [&](const uint32_t wantPos, const size_t wantBytes) -> bool {
        if (wantPos >= bufFilePos && static_cast<uint64_t>(wantPos - bufFilePos) + wantBytes <= bufLen) {
          return true;
        }
        if (wantPos >= limit) {
          return false;
        }
        const size_t avail = static_cast<size_t>(limit - wantPos);
        const size_t toRead = std::min(bufCap, avail);
        if (toRead < wantBytes) {
          return false;
        }
        if (!reader.seek(wantPos)) {
          return false;
        }
        const size_t got = readChunk(reader, buf, toRead);
        if (got < wantBytes) {
          return false;
        }
        bufFilePos = wantPos;
        bufLen = got;
        return true;
      };

      while (pos + CD_HEADER_SIZE <= limit) {
        if (!ensureBuffered(pos, CD_HEADER_SIZE)) {
          return false;
        }
        const uint8_t* h = buf + (pos - bufFilePos);
        if (readLe32(h) != ZIP_CENTRAL_DIR_SIG) {
          return false;
        }

        const uint16_t method = readLe16(h + 10);
        const uint32_t compSize = readLe32(h + 20);
        const uint32_t uncompSize = readLe32(h + 24);
        const uint16_t nameLen = readLe16(h + 28);
        const uint16_t extraLen = readLe16(h + 30);
        const uint16_t commentLen = readLe16(h + 32);
        const uint32_t localHeaderOffset = readLe32(h + 42);
        const uint32_t namePos = pos + CD_HEADER_SIZE;
        const uint32_t nextPos = namePos + nameLen + extraLen + commentLen;
        if (nextPos > limit || nextPos <= pos) {
          return false;
        }

        if (nameLen == pathLen) {
          bool matched = false;
          if (nameLen <= bufCap && ensureBuffered(namePos, nameLen)) {
            matched = std::memcmp(buf + (namePos - bufFilePos), path, pathLen) == 0;
          } else {
            uint8_t nameBuf[256];
            if (reader.seek(namePos) && readChunk(reader, nameBuf, pathLen) == pathLen) {
              matched = std::memcmp(nameBuf, path, pathLen) == 0;
              // Reader position moved; invalidate the sequential buffer cache.
              bufLen = 0;
            }
          }
          if (matched) {
            outEntry.hash = hash;
            outEntry.nameLen = nameLen;
            outEntry.method = method;
            outEntry.compressedSize = compSize;
            outEntry.uncompressedSize = uncompSize;
            outEntry.localHeaderOffset = localHeaderOffset;
            outEntry.valid = true;
            centralDirCursor_ = (nextPos < centralDirEnd_) ? nextPos : centralDirOffset_;
            return true;
          }
        }

        pos = nextPos;
      }
      return false;
    };

    if (scanRange(startCursor, centralDirEnd_)) {
      return true;
    }
    if (startCursor > centralDirOffset_) {
      return scanRange(centralDirOffset_, startCursor);
    }
    return false;
  }
};

}  // namespace epub_zip
