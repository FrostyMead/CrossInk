#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

struct MockStorageStats {
  size_t openCount = 0;
  size_t writeCalls = 0;
  size_t bytesWritten = 0;
  size_t readCalls = 0;
  size_t bytesRead = 0;
  size_t seekCalls = 0;

  void reset() { *this = MockStorageStats{}; }
};

inline MockStorageStats gMockStorageStats;
inline std::unordered_map<std::string, std::vector<uint8_t>> gMockFiles;

class HalFile {
 public:
  std::string path;
  bool openFlag = false;
  size_t pos = 0;

  bool isOpen() const { return openFlag; }
  explicit operator bool() const { return openFlag; }

  void close() { openFlag = false; }

  size_t size() const {
    auto it = gMockFiles.find(path);
    return it == gMockFiles.end() ? 0 : it->second.size();
  }

  bool seek(const size_t newPos) {
    if (!openFlag) return false;
    gMockStorageStats.seekCalls++;
    pos = newPos;
    return true;
  }

  size_t write(const void* src, const size_t len) {
    if (!openFlag) return 0;
    gMockStorageStats.writeCalls++;
    gMockStorageStats.bytesWritten += len;
    auto& buf = gMockFiles[path];
    if (pos + len > buf.size()) {
      buf.resize(pos + len, 0);
    }
    std::memcpy(buf.data() + pos, src, len);
    pos += len;
    return len;
  }

  int read(void* dst, const size_t len) {
    if (!openFlag) return -1;
    gMockStorageStats.readCalls++;
    auto it = gMockFiles.find(path);
    if (it == gMockFiles.end() || pos >= it->second.size()) return 0;
    const size_t avail = it->second.size() - pos;
    const size_t take = len < avail ? len : avail;
    std::memcpy(dst, it->second.data() + pos, take);
    pos += take;
    gMockStorageStats.bytesRead += take;
    return static_cast<int>(take);
  }
};

using FsFile = HalFile;

class MockStorage {
 public:
  bool openFileForWrite(const char*, const std::string& path, HalFile& file) {
    gMockStorageStats.openCount++;
    gMockFiles[path].clear();
    file.path = path;
    file.pos = 0;
    file.openFlag = true;
    return true;
  }

  bool openFileForRead(const char*, const std::string& path, HalFile& file) {
    auto it = gMockFiles.find(path);
    if (it == gMockFiles.end()) return false;
    gMockStorageStats.openCount++;
    file.path = path;
    file.pos = 0;
    file.openFlag = true;
    return true;
  }

  bool remove(const char* path) {
    gMockFiles.erase(path);
    return true;
  }
};

inline MockStorage Storage;
