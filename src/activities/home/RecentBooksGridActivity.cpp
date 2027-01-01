#include "RecentBooksGridActivity.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>
#include <Xtc.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <string_view>

#include "BookActions.h"
#include "CrossPointSettings.h"
#include "FileBrowserActionActivity.h"
#include "MappedInputManager.h"
#include "RecentBookProgress.h"
#include "RecentBooksStore.h"
#include "activities/reader/EpubReaderActivity.h"
#include "activities/util/ConfirmationActivity.h"
#include "activities/util/OptionSelectionActivity.h"
#include "components/CompactHeader.h"
#include "components/TouchHeaderBackButton.h"
#include "components/UITheme.h"
#include "components/UiAppHelpers.h"
#include "fontIds.h"

namespace {
constexpr int kCoverCornerRadius = 10;
constexpr int kGridColumns = 3;
constexpr int kTitleStripHeight = 32;
constexpr int kTitleGridGap = 8;
constexpr int kCoverTitleGap = 5;
constexpr int kSelectionPadding = 4;
constexpr int kSelectionOutlineGap = 2;
constexpr int kSelectionOuterInset = kSelectionPadding + kSelectionOutlineGap;
constexpr unsigned long kLongPressMs = 1000;
constexpr unsigned long kActionFeedbackMs = 1000;
constexpr float kCircleRadians = 6.2831853f;
constexpr float kCircleRadiansPerPercent = kCircleRadians / 100.0f;

bool isSystemLibraryEntry(const std::string_view name) {
  if (name.empty() || name.front() == '.') return true;
  return name == "System Volume Information" || name == "$RECYCLE.BIN" || name == "desktop.ini" ||
         name == "Thumbs.db" || name == "IndexerVolumeGuid" || name == "WPSettings.dat" || name.rfind("._", 0) == 0;
}

bool isSupportedBookFile(const std::string_view name) {
  return FsHelpers::hasEpubExtension(name) || FsHelpers::hasXtcExtension(name) || FsHelpers::hasTxtExtension(name) ||
         FsHelpers::hasMarkdownExtension(name);
}

std::string buildLibraryPath(const std::string& directory, const char* name) {
  std::string path;
  path.reserve(directory.size() + std::strlen(name) + 1);
  path = directory;
  if (path.empty() || path.back() != '/') path += '/';
  path += name;
  return path;
}

std::string titleFromBookPath(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  const size_t nameStart = slash == std::string::npos ? 0 : slash + 1;
  const size_t extension = path.find_last_of('.');
  const size_t nameLength =
      extension != std::string::npos && extension > nameStart ? extension - nameStart : std::string::npos;
  return path.substr(nameStart, nameLength);
}

std::string nameFromPath(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return path.substr(slash == std::string::npos ? 0 : slash + 1);
}

bool isLibraryRootPath(const std::string& path) { return path == "/Books" || path == "/Comics"; }

void drawInlineProgressCircle(const GfxRenderer& renderer, const int x, const int y, const int size,
                              const float progressPercent) {
  const int radius = size / 2;
  if (radius <= 2) return;

  const int centerX = x + radius;
  const int centerY = y + radius;
  const int outerRadius = radius;
  const int innerRadius = std::max(1, radius - std::max(2, size / 4));
  const int outerRadiusSq = outerRadius * outerRadius;
  const int innerRadiusSq = innerRadius * innerRadius;
  const float sweepRadians = std::clamp(progressPercent, 0.0f, 100.0f) * kCircleRadiansPerPercent;

  for (int dy = -outerRadius; dy <= outerRadius; ++dy) {
    for (int dx = -outerRadius; dx <= outerRadius; ++dx) {
      const int distanceSq = dx * dx + dy * dy;
      if (distanceSq > outerRadiusSq || distanceSq < innerRadiusSq) {
        continue;
      }

      const int px = centerX + dx;
      const int py = centerY + dy;
      renderer.fillRectDither(px, py, 1, 1, Color::LightGray);

      float angle = std::atan2(static_cast<float>(dx), static_cast<float>(-dy));
      if (angle < 0.0f) {
        angle += kCircleRadians;
      }
      if (angle <= sweepRadians) {
        renderer.drawPixel(px, py, true);
      }
    }
  }
}

int moveHorizontalInGrid(const int currentIndex, const int totalItems, const bool moveRight) {
  if (totalItems <= 0) return 0;
  return moveRight ? ButtonNavigator::nextIndex(currentIndex, totalItems)
                   : ButtonNavigator::previousIndex(currentIndex, totalItems);
}

int moveVerticalInGrid(const int currentIndex, const int totalItems, const int columns, const int itemsPerPage,
                       const bool moveDown) {
  if (totalItems <= 0 || columns <= 0) return 0;

  const int safeItemsPerPage = std::max(columns, itemsPerPage);
  // Contract: safeItemsPerPage should describe whole grid rows. Partial rows
  // are allowed only on the final page after totalItems is applied below.
  if (safeItemsPerPage % columns != 0) {
    LOG_ERR("RBGA", "moveVerticalInGrid requires whole rows (itemsPerPage=%d columns=%d)", safeItemsPerPage, columns);
    return currentIndex;
  }
  const int totalPages = (totalItems + safeItemsPerPage - 1) / safeItemsPerPage;
  const int currentPage = currentIndex / safeItemsPerPage;
  const int indexInPage = currentIndex % safeItemsPerPage;
  const int currentRow = indexInPage / columns;
  const int currentColumn = indexInPage % columns;
  const int rowsPerPage = safeItemsPerPage / columns;

  if (moveDown) {
    if (currentRow < rowsPerPage - 1) {
      const int nextRowCandidate = currentIndex + columns;
      if (nextRowCandidate < totalItems && (nextRowCandidate / safeItemsPerPage) == currentPage) {
        return nextRowCandidate;
      }
    }

    const int nextPage = (currentPage + 1) % totalPages;
    const int nextPageStart = nextPage * safeItemsPerPage;
    const int nextPageCount = std::min(safeItemsPerPage, totalItems - nextPageStart);
    if (nextPageCount <= 0) return currentIndex;

    if (currentColumn < nextPageCount) {
      return nextPageStart + currentColumn;
    }
    return nextPageStart + nextPageCount - 1;
  }

  if (currentRow > 0) {
    return currentIndex - columns;
  }

  const int previousPage = (currentPage - 1 + totalPages) % totalPages;
  const int previousPageStart = previousPage * safeItemsPerPage;
  const int previousPageCount = std::min(safeItemsPerPage, totalItems - previousPageStart);
  if (previousPageCount <= 0) return currentIndex;

  int previousPageCandidate = previousPageStart + ((previousPageCount - 1) / columns) * columns + currentColumn;
  while (previousPageCandidate >= previousPageStart + previousPageCount) {
    previousPageCandidate -= columns;
  }
  return std::max(previousPageStart, previousPageCandidate);
}

void updateRecentBookCover(const RecentBook& book, const bool inRecentStore) {
  if (!inRecentStore) return;
  if (!RECENT_BOOKS.updateBook(book.path, book.title, book.author, book.coverBmpPath, book.coverState)) {
    LOG_ERR("RBGA", "failed to update recent book metadata: %s", book.path.c_str());
  }
}

void markCoverMissing(RecentBook& book, const bool inRecentStore) {
  book.coverBmpPath.clear();
  book.coverState = RecentBook::CoverState::Missing;
  updateRecentBookCover(book, inRecentStore);
}

bool hasThumbnailPlaceholder(const std::string& coverBmpPath) {
  return coverBmpPath.find("[WIDTH]") != std::string::npos || coverBmpPath.find("[HEIGHT]") != std::string::npos;
}

bool needsCoverThumbGeneration(const RecentBook& book, const std::string& thumbPath) {
  if (thumbPath.empty() || !Storage.exists(thumbPath.c_str())) {
    return true;
  }
  if (!FsHelpers::hasXtcExtension(book.path)) {
    return false;
  }

  FsFile file;
  if (!Storage.openFileForRead("RBGA", thumbPath, file)) {
    return true;
  }
  Bitmap bitmap(file);
  const bool hasExpectedSize = bitmap.parseHeaders() == BmpReaderError::Ok &&
                               bitmap.getWidth() == RecentBooksGridActivity::COVER_WIDTH &&
                               bitmap.getHeight() == RecentBooksGridActivity::COVER_HEIGHT;
  file.close();
  return !hasExpectedSize;
}

void calculateCoverFillCrop(const Bitmap& bitmap, float& cropX, float& cropY) {
  cropX = 0.0f;
  cropY = 0.0f;
  const float srcW = static_cast<float>(bitmap.getWidth());
  const float srcH = static_cast<float>(bitmap.getHeight());
  if (srcW <= 0.0f || srcH <= 0.0f) return;

  const float srcRatio = srcW / srcH;
  const float targetRatio = static_cast<float>(RecentBooksGridActivity::COVER_WIDTH) /
                            static_cast<float>(RecentBooksGridActivity::COVER_HEIGHT);
  if (srcRatio > targetRatio) {
    cropX = std::max(0.0f, 1.0f - (targetRatio / srcRatio));
  } else if (srcRatio < targetRatio) {
    cropY = std::max(0.0f, 1.0f - (srcRatio / targetRatio));
  }
}

std::string getReusableCoverPath(const RecentBook& book) {
  if (FsHelpers::hasEpubExtension(book.path)) {
    return Epub(book.path, "/.crosspoint").getThumbBmpPath();
  }
  if (FsHelpers::hasXtcExtension(book.path)) {
    return Xtc(book.path, "/.crosspoint").getThumbBmpPath();
  }
  return book.coverBmpPath;
}

void ensureReusableCoverPath(RecentBook& book, const bool inRecentStore) {
  if (book.coverState == RecentBook::CoverState::Missing || hasThumbnailPlaceholder(book.coverBmpPath)) {
    return;
  }

  const std::string reusablePath = getReusableCoverPath(book);
  if (reusablePath.empty() || reusablePath == book.coverBmpPath) {
    return;
  }

  book.coverBmpPath = reusablePath;
  updateRecentBookCover(book, inRecentStore);
}
}  // namespace

void RecentBooksGridActivity::clearScanDirectories() {
  for (auto& directory : scanDirectories) {
    std::string{}.swap(directory);
  }
}

void RecentBooksGridActivity::appendBookFile(const std::string& path) {
  BookState entry;
  entry.book.path = path;
  considerEntry(std::move(entry));
}

void RecentBooksGridActivity::discoverBooks() {
  if (!scanNameBuffer) return;

  clearScanDirectories();
  scanDirectories[0] = "/";
  size_t directoryCount = 1;
  size_t directoryIndex = 0;
  bool directoryLimitReached = false;

  while (directoryIndex < directoryCount) {
    const std::string directoryPath = scanDirectories[directoryIndex++];
    auto directory = Storage.open(directoryPath.c_str());
    if (!directory || !directory.isDirectory()) {
      if (directory) directory.close();
      LOG_ERR("RBGA", "failed to scan library directory: %s", directoryPath.c_str());
      continue;
    }
    directory.rewindDirectory();

    for (auto entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
      entry.getName(scanNameBuffer.get(), SCAN_NAME_BUFFER_SIZE);
      const bool isDirectory = entry.isDirectory();
      entry.close();

      const std::string_view name(scanNameBuffer.get());
      if (isSystemLibraryEntry(name)) continue;

      const std::string fullPath = buildLibraryPath(directoryPath, scanNameBuffer.get());
      if (isDirectory) {
        // Books and Comics are browsed through their own shelves. The virtual
        // Unsorted collection only preserves files that still live elsewhere.
        if (isLibraryRootPath(fullPath)) continue;
        if (directoryCount < MAX_SCAN_DIRECTORIES) {
          scanDirectories[directoryCount++] = fullPath;
        } else {
          directoryLimitReached = true;
        }
        continue;
      }
      if (!isSupportedBookFile(name)) continue;
      appendBookFile(fullPath);
    }

#ifndef SIMULATOR
    if (directory.allocationFailed()) {
      LOG_ERR("RBGA", "library scan stopped early after directory-entry allocation failed");
      directory.close();
      break;
    }
#endif
    directory.close();
  }

  clearScanDirectories();
  if (directoryLimitReached) {
    LOG_ERR("RBGA", "library scan reached the %u-directory safety limit", static_cast<unsigned>(MAX_SCAN_DIRECTORIES));
  }
}

bool RecentBooksGridActivity::hasUnsortedBooks() {
  if (!scanNameBuffer) return false;

  clearScanDirectories();
  scanDirectories[0] = "/";
  size_t directoryCount = 1;
  size_t directoryIndex = 0;

  while (directoryIndex < directoryCount) {
    const std::string directoryPath = scanDirectories[directoryIndex++];
    auto directory = Storage.open(directoryPath.c_str());
    if (!directory || !directory.isDirectory()) {
      if (directory) directory.close();
      continue;
    }
    directory.rewindDirectory();

    for (auto entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
      entry.getName(scanNameBuffer.get(), SCAN_NAME_BUFFER_SIZE);
      const bool isDirectory = entry.isDirectory();
      entry.close();

      const std::string_view name(scanNameBuffer.get());
      if (isSystemLibraryEntry(name)) continue;

      const std::string fullPath = buildLibraryPath(directoryPath, scanNameBuffer.get());
      if (isDirectory) {
        if (!isLibraryRootPath(fullPath) && directoryCount < MAX_SCAN_DIRECTORIES) {
          scanDirectories[directoryCount++] = fullPath;
        }
      } else if (isSupportedBookFile(name)) {
        directory.close();
        clearScanDirectories();
        return true;
      }
    }
    directory.close();
  }

  clearScanDirectories();
  return false;
}

void RecentBooksGridActivity::loadDirectory() {
  auto directory = Storage.open(currentDirectory.c_str());
  if (!directory || !directory.isDirectory()) {
    if (directory) directory.close();
    LOG_ERR("RBGA", "failed to open library directory: %s", currentDirectory.c_str());
    return;
  }
  directory.rewindDirectory();

  for (auto entry = directory.openNextFile(); entry; entry = directory.openNextFile()) {
    entry.getName(scanNameBuffer.get(), SCAN_NAME_BUFFER_SIZE);
    const bool isDirectory = entry.isDirectory();
    entry.close();

    const std::string_view name(scanNameBuffer.get());
    if (isSystemLibraryEntry(name)) continue;

    const std::string fullPath = buildLibraryPath(currentDirectory, scanNameBuffer.get());
    if (isDirectory) {
      RecentBook folder;
      folder.path = fullPath;
      considerEntry(BookState{std::move(folder), -1.0f, false, false, true, false});
    } else if (isSupportedBookFile(name)) {
      appendBookFile(fullPath);
    }
  }

#ifndef SIMULATOR
  if (directory.allocationFailed()) {
    LOG_ERR("RBGA", "library directory stopped early after directory-entry allocation failed");
  }
#endif
  directory.close();
}

bool RecentBooksGridActivity::shelfLess(const BookState& a, const BookState& b) {
  if (a.isUnsortedCollection != b.isUnsortedCollection) return a.isUnsortedCollection;
  if (a.isDirectory != b.isDirectory) return a.isDirectory;
  // Cover generation can change the displayed title between scans. Keep
  // the cursor stable even for identical titles and case-equivalent paths.
  if (FsHelpers::naturalLess(a.book.path, b.book.path)) return true;
  if (FsHelpers::naturalLess(b.book.path, a.book.path)) return false;
  return a.book.path < b.book.path;
}

void RecentBooksGridActivity::considerEntry(BookState entry) {
  ++shelfSize;
  const auto before = [this](const BookState& a, const BookState& b) {
    return backwards ? shelfLess(b, a) : shelfLess(a, b);
  };
  if (!boundary.book.path.empty() && !before(boundary, entry)) return;
  if (static_cast<int>(recentBooks.size()) == windowLimit) {
    if (!before(entry, recentBooks.front())) return;
    std::pop_heap(recentBooks.begin(), recentBooks.end(), before);
    recentBooks.pop_back();
  }
  recentBooks.push_back(std::move(entry));
  std::push_heap(recentBooks.begin(), recentBooks.end(), before);
}

void RecentBooksGridActivity::loadBooks(const int start) {
  const int last = shelfSize > 0 ? ((shelfSize - 1) / MAX_LIBRARY_BOOKS) * MAX_LIBRARY_BOOKS : 0;
  // Wrapping directly from the first to the last window needs only the tail.
  backwards = start > 0 && (start < windowStart || (windowStart == 0 && start == last));
  windowLimit = backwards && start == last ? shelfSize - start : MAX_LIBRARY_BOOKS;
  if (start > 0 && !recentBooks.empty() && !(backwards && start == last)) {
    boundary = std::move(backwards ? recentBooks.front() : recentBooks.back());
  }
  windowStart = start;
  shelfSize = 0;
  loadedPageStart = NO_PAGE_LOADED;
  recentBooks.clear();
  recentBooks.reserve(MAX_LIBRARY_BOOKS);
  if (!scanNameBuffer) return;
  if (showingUnsorted) {
    discoverBooks();
  } else {
    loadDirectory();
  }
  if (isAtLibraryRoot() && section == LibrarySection::Books && hasUnsortedBooks()) {
    RecentBook unsorted;
    unsorted.path = "/";
    unsorted.title = tr(STR_UNSORTED);
    considerEntry(BookState{std::move(unsorted), -1.0f, false, false, true, true});
  }
  boundary = {};
  std::sort(recentBooks.begin(), recentBooks.end(), shelfLess);
  // A changed card or partial scan can invalidate the previous cursor.
  if (start && static_cast<int>(recentBooks.size()) != std::min(MAX_LIBRARY_BOOKS, shelfSize - start)) {
    loadBooks();
    return;
  }

  // Resolve metadata only for retained entries, never for discarded candidates.
  const auto& storedBooks = RECENT_BOOKS.getBooks();
  for (auto& state : recentBooks) {
    if (state.isUnsortedCollection) continue;
    auto& book = state.book;
    if (state.isDirectory) {
      book.title = nameFromPath(book.path);
      continue;
    }
    const auto stored = std::find(storedBooks.begin(), storedBooks.end(), book);
    if (stored != storedBooks.end()) {
      book = *stored;
      state.inRecentStore = true;
    } else {
      book.title = titleFromBookPath(book.path);
      book.coverBmpPath = getReusableCoverPath(book);
    }
  }
}

void RecentBooksGridActivity::selectGlobal(const int index) {
  const int start = (index / MAX_LIBRARY_BOOKS) * MAX_LIBRARY_BOOKS;
  if (start != windowStart) {
    RenderLock lock(*this);
    loadBooks(start);
  }
  selectorIndex = std::clamp(index - windowStart, 0, std::max(0, static_cast<int>(recentBooks.size()) - 1));
  ensureProgressLoaded(selectorIndex);
  requestUpdate();
}

void RecentBooksGridActivity::ensureProgressLoaded(const int index) {
  if (index < 0 || index >= static_cast<int>(recentBooks.size())) return;
  if (recentBooks[index].isDirectory) return;
  if (recentBooks[index].progressLoaded) {
    return;
  }

  recentBooks[index].progress = RecentBookProgress::loadPercent(recentBooks[index].book);
  recentBooks[index].progressLoaded = true;
}

void RecentBooksGridActivity::loadPageCovers(int pageStart) {
  const int pageEnd = std::min(pageStart + BOOKS_PER_PAGE, static_cast<int>(recentBooks.size()));

  bool needsGeneration = false;
  for (int i = pageStart; i < pageEnd; ++i) {
    BookState& state = recentBooks[i];
    if (state.isDirectory) continue;
    RecentBook& book = state.book;
    ensureReusableCoverPath(book, state.inRecentStore);
    if (book.coverBmpPath.empty()) {
      continue;
    }
    const std::string thumbPath = UITheme::getCoverThumbPath(book.coverBmpPath, COVER_WIDTH, COVER_HEIGHT);
    if (needsCoverThumbGeneration(book, thumbPath)) {
      needsGeneration = true;
      break;
    }
  }
  if (!needsGeneration) {
    loadedPageStart = pageStart;
    return;
  }

  bool showingLoading = false;
  Rect popupRect;
  const int totalToProcess = pageEnd - pageStart;
  int processedCount = 0;

  for (int i = pageStart; i < pageEnd; ++i) {
    BookState& state = recentBooks[i];
    if (state.isDirectory) {
      processedCount++;
      continue;
    }
    RecentBook& book = state.book;
    if (book.coverBmpPath.empty()) {
      processedCount++;
      continue;
    }
    const std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, COVER_WIDTH, COVER_HEIGHT);
    if (needsCoverThumbGeneration(book, coverPath)) {
      if (FsHelpers::hasEpubExtension(book.path)) {
        Epub epub(book.path, "/.crosspoint");
        if (epub.load(true, true, Epub::XLocationLoadMode::Skip)) {
          if (!epub.getTitle().empty()) book.title = epub.getTitle();
          book.author = epub.getAuthor();
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + (processedCount * 90) / totalToProcess);
          if (epub.generateThumbBmp(COVER_WIDTH, COVER_HEIGHT, &renderer, SETTINGS.getReaderFontId())) {
            const std::string reusablePath = epub.getThumbBmpPath();
            book.coverBmpPath = reusablePath;
            updateRecentBookCover(book, state.inRecentStore);
          } else if (!epub.hasCoverImage()) {
            markCoverMissing(book, state.inRecentStore);
          }
        }
      } else if (FsHelpers::hasXtcExtension(book.path)) {
        Xtc xtc(book.path, "/.crosspoint");
        if (xtc.load()) {
          if (!xtc.getTitle().empty()) book.title = xtc.getTitle();
          book.author = xtc.getAuthor();
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + (processedCount * 90) / totalToProcess);
          if (xtc.generateThumbBmp(COVER_WIDTH, COVER_HEIGHT)) {
            const std::string reusablePath = xtc.getThumbBmpPath();
            book.coverBmpPath = reusablePath;
            updateRecentBookCover(book, state.inRecentStore);
          }
        }
      }
    }
    processedCount++;
  }

  loadedPageStart = pageStart;
  if (showingLoading) {
    requestUpdate();
  }
}

bool RecentBooksGridActivity::isAtLibraryRoot() const { return !showingUnsorted && currentDirectory == libraryRoot; }

const char* RecentBooksGridActivity::sectionTitle() const {
  return section == LibrarySection::Books ? tr(STR_BOOKS) : tr(STR_COMICS);
}

std::string RecentBooksGridActivity::headerTitle() const {
  if (showingUnsorted) return tr(STR_UNSORTED);
  if (isAtLibraryRoot()) return sectionTitle();
  return nameFromPath(currentDirectory);
}

void RecentBooksGridActivity::openEntry(const int index) {
  if (index < 0 || index >= static_cast<int>(recentBooks.size())) return;
  const BookState& state = recentBooks[index];
  if (!state.isDirectory) {
    onSelectBook(state.book.path);
    return;
  }

  showingUnsorted = state.isUnsortedCollection;
  currentDirectory = showingUnsorted ? "/" : state.book.path;
  selectorIndex = 0;
  loadedPageStart = NO_PAGE_LOADED;
  loadBooks();
  ensureProgressLoaded(selectorIndex);
  requestUpdate(true);
}

void RecentBooksGridActivity::navigateBack() {
  if (isAtLibraryRoot()) {
    onGoHome();
    return;
  }

  if (showingUnsorted) {
    showingUnsorted = false;
    currentDirectory = libraryRoot;
  } else {
    const size_t slash = currentDirectory.find_last_of('/');
    currentDirectory = slash == std::string::npos || slash == 0 ? libraryRoot : currentDirectory.substr(0, slash);
    if (currentDirectory.size() < libraryRoot.size() ||
        currentDirectory.compare(0, libraryRoot.size(), libraryRoot) != 0) {
      currentDirectory = libraryRoot;
    }
  }

  selectorIndex = 0;
  loadedPageStart = NO_PAGE_LOADED;
  loadBooks();
  ensureProgressLoaded(selectorIndex);
  requestUpdate(true);
}

void RecentBooksGridActivity::onEnter() {
  Activity::onEnter();
  // The reusable scan buffer is too large for the activity task's small stack.
  scanNameBuffer = makeUniqueNoThrow<char[]>(SCAN_NAME_BUFFER_SIZE);
  if (!scanNameBuffer) {
    LOG_ERR("RBGA", "library scan name buffer allocation failed (%u bytes)",
            static_cast<unsigned>(SCAN_NAME_BUFFER_SIZE));
  }
  for (const char* root : {"/Books", "/Comics"}) {
    if (!Storage.exists(root) && !Storage.mkdir(root, true)) {
      LOG_ERR("RBGA", "failed to create library root: %s", root);
    }
  }
  loadBooks();
  selectorIndex = 0;
  loadedPageStart = NO_PAGE_LOADED;
  ensureProgressLoaded(selectorIndex);
  requestUpdate();
}

void RecentBooksGridActivity::onExit() {
  Activity::onExit();
  recentBooks.clear();
  scanNameBuffer.reset();
  clearScanDirectories();
}

int RecentBooksGridActivity::bookIndexFromPoint(const int x, const int y) {
  if (recentBooks.empty()) return -1;

  const auto pageWidth = renderer.getScreenWidth();
  const auto& metrics = UITheme::getInstance().getMetrics();
  const int contentTop = CompactHeader::contentTop(metrics);
  const int gridSpacing = metrics.verticalSpacing;
  const int rowSpacing = gridSpacing + 4;
  const int titleLineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int tileHeight = COVER_HEIGHT + kCoverTitleGap + titleLineHeight;
  const int totalGridWidth = kGridColumns * COVER_WIDTH + (kGridColumns - 1) * gridSpacing;
  const int startXOffset = (pageWidth - totalGridWidth) / 2;
  const int totalBooks = static_cast<int>(recentBooks.size());
  const int safeSelector = std::clamp(selectorIndex, 0, totalBooks - 1);
  const int currentPage = (safeSelector / BOOKS_PER_PAGE);
  const int pageStart = currentPage * BOOKS_PER_PAGE;
  const int pageCount = std::min(BOOKS_PER_PAGE, totalBooks - pageStart);

  for (int i = 0; i < pageCount; ++i) {
    const int col = i % kGridColumns;
    const int row = i / kGridColumns;
    const int coverX = startXOffset + col * (COVER_WIDTH + gridSpacing);
    const int coverY = contentTop + kTitleStripHeight + kTitleGridGap + row * (tileHeight + rowSpacing);
    const int hitX = coverX - kSelectionOuterInset;
    const int hitY = coverY - kSelectionOuterInset;
    const int hitWidth = COVER_WIDTH + kSelectionOuterInset * 2;
    const int hitHeight = tileHeight + kSelectionOuterInset * 2;
    if (x >= hitX && x < hitX + hitWidth && y >= hitY && y < hitY + hitHeight) {
      return pageStart + i;
    }
  }

  return -1;
}

void RecentBooksGridActivity::loop() {
  if (pendingCacheDeletedFeedback && millis() - cacheDeletedFeedbackShowTime >= kActionFeedbackMs) {
    pendingCacheDeletedFeedback = false;
    requestUpdate();
    return;
  }

  if (TouchHeaderBackButton::wasTapped(mappedInput, TouchHeaderBackButton::compactHeaderRect(renderer))) {
    navigateBack();
    return;
  }
  if (longPressFired) {
    if (!mappedInput.isPressed(MappedInputManager::Button::Confirm)) {
      longPressFired = false;
    }
    return;
  }

  if (!recentBooks.empty() && selectorIndex >= 0 && selectorIndex < static_cast<int>(recentBooks.size()) &&
      !recentBooks[selectorIndex].isDirectory && mappedInput.isPressed(MappedInputManager::Button::Confirm) &&
      mappedInput.getHeldTime() >= kLongPressMs) {
    longPressFired = true;
    showBookActionMenu(selectorIndex, true);
    return;
  }

  int touchX = 0;
  int touchY = 0;
  if (mappedInput.isScreenTouchLongPress(touchX, touchY, kLongPressMs)) {
    const int touchedIndex = bookIndexFromPoint(touchX, touchY);
    if (touchedIndex >= 0) {
      selectorIndex = touchedIndex;
      ensureProgressLoaded(selectorIndex);
      if (recentBooks[selectorIndex].isDirectory) return;
      mappedInput.suppressNextTouchTap();
      longPressFired = true;
      showBookActionMenu(selectorIndex, true);
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (!recentBooks.empty() && selectorIndex >= 0 && selectorIndex < static_cast<int>(recentBooks.size())) {
      openEntry(selectorIndex);
      return;
    }
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    navigateBack();
    return;
  }

  const int listSize = shelfSize;
  enum class NavDirection { Right, Left, Down, Up };
  auto handleNav = [this, listSize](NavDirection direction) {
    int index = windowStart + selectorIndex;
    switch (direction) {
      case NavDirection::Right:
        index = moveHorizontalInGrid(index, listSize, true);
        break;
      case NavDirection::Left:
        index = moveHorizontalInGrid(index, listSize, false);
        break;
      case NavDirection::Down:
        index = moveVerticalInGrid(index, listSize, kGridColumns, BOOKS_PER_PAGE, true);
        break;
      case NavDirection::Up:
        index = moveVerticalInGrid(index, listSize, kGridColumns, BOOKS_PER_PAGE, false);
        break;
    }
    selectGlobal(index);
  };
  auto handlePageSwipe = [this, listSize](const bool nextPage) {
    const int index = windowStart + selectorIndex;
    selectGlobal(nextPage ? ButtonNavigator::nextPageIndex(index, listSize, BOOKS_PER_PAGE)
                          : ButtonNavigator::previousPageIndex(index, listSize, BOOKS_PER_PAGE));
  };

  const auto swipe = mappedInput.wasSwipe();
  if (swipe != MappedInputManager::SwipeDir::None) {
    if (listSize > BOOKS_PER_PAGE) {
      const bool nextPage = swipe == MappedInputManager::SwipeDir::Left || swipe == MappedInputManager::SwipeDir::Up;
      handlePageSwipe(nextPage);
    }
    return;
  }

  if (mappedInput.wasScreenTapped(touchX, touchY)) {
    const int touchedIndex = bookIndexFromPoint(touchX, touchY);
    if (touchedIndex >= 0) {
      selectorIndex = touchedIndex;
      ensureProgressLoaded(selectorIndex);
      openEntry(selectorIndex);
      return;
    }
  }

  buttonNavigator.onRelease({MappedInputManager::Button::Right}, [&] { handleNav(NavDirection::Right); });
  buttonNavigator.onRelease({MappedInputManager::Button::Left}, [&] { handleNav(NavDirection::Left); });
  buttonNavigator.onRelease({MappedInputManager::Button::Down}, [&] { handleNav(NavDirection::Down); });
  buttonNavigator.onRelease({MappedInputManager::Button::Up}, [&] { handleNav(NavDirection::Up); });

  buttonNavigator.onContinuous({MappedInputManager::Button::Right}, [&] { handleNav(NavDirection::Right); });
  buttonNavigator.onContinuous({MappedInputManager::Button::Left}, [&] { handleNav(NavDirection::Left); });
  buttonNavigator.onContinuous({MappedInputManager::Button::Down}, [&] { handleNav(NavDirection::Down); });
  buttonNavigator.onContinuous({MappedInputManager::Button::Up}, [&] { handleNav(NavDirection::Up); });
}

void RecentBooksGridActivity::reloadAfterBookAction() {
  const int previousIndex = windowStart + selectorIndex;
  loadBooks();
  if (previousIndex >= MAX_LIBRARY_BOOKS && shelfSize > 0) {
    const int target = std::min(previousIndex, shelfSize - 1);
    while (windowStart + MAX_LIBRARY_BOOKS <= target) {
      const int next = windowStart + MAX_LIBRARY_BOOKS;
      loadBooks(next);
      if (windowStart != next) break;
    }
    selectorIndex = target - windowStart;
  }
  if (recentBooks.empty()) {
    selectorIndex = 0;
  } else if (selectorIndex >= static_cast<int>(recentBooks.size())) {
    selectorIndex = static_cast<int>(recentBooks.size()) - 1;
  }
  loadedPageStart = NO_PAGE_LOADED;
  ensureProgressLoaded(selectorIndex);
  requestUpdate(true);
}

void RecentBooksGridActivity::promptDeleteBook(const RecentBook& book) {
  const std::string path = book.path;
  auto handler = [this, path](const ActivityResult& res) {
    if (res.isCancelled) {
      return;
    }

    BookActions::clearFileMetadata(path);
    if (!Storage.remove(path.c_str())) {
      LOG_ERR("RBGA", "Failed to delete file: %s", path.c_str());
      return;
    }

    RECENT_BOOKS.removeByPath(path);
    reloadAfterBookAction();
  };

  const std::string heading = tr(STR_DELETE) + std::string("? ");
  startActivityForResult(std::make_unique<ConfirmationActivity>(renderer, mappedInput, heading, book.title),
                         std::move(handler));
}

void RecentBooksGridActivity::promptRemoveBook(const std::string& path, const std::string& title) {
  auto handler = [this, path](const ActivityResult& res) {
    if (res.isCancelled) {
      return;
    }
    if (RECENT_BOOKS.removeByPath(path)) {
      reloadAfterBookAction();
    }
  };

  startActivityForResult(
      std::make_unique<ConfirmationActivity>(renderer, mappedInput, tr(STR_REMOVE_FROM_RECENTS), title),
      std::move(handler));
}

void RecentBooksGridActivity::showBookActionMenu(const int bookIndex, const bool ignoreInitialConfirmRelease) {
  if (bookIndex < 0 || bookIndex >= static_cast<int>(recentBooks.size())) return;
  if (recentBooks[bookIndex].isDirectory) return;

  const BookState& state = recentBooks[bookIndex];
  const RecentBook book = state.book;
  std::vector<FileBrowserActionActivity::MenuItem> items =
      BookActions::buildBookActionItems(book.path, state.inRecentStore);
  if (BookActions::canSendNearby(book.path)) {
    items.push_back({FileBrowserAction::SendNearby, StrId::STR_SEND_NEARBY_BOOK});
  }

  startActivityForResult(
      std::make_unique<FileBrowserActionActivity>(renderer, mappedInput, book.title, std::move(items),
                                                  ignoreInitialConfirmRelease),
      [this, book](const ActivityResult& result) {
        longPressFired = false;
        if (result.isCancelled) {
          return;
        }

        const auto* actionResult = std::get_if<FileBrowserActionResult>(&result.data);
        if (!actionResult) {
          LOG_ERR("RBGA", "Book action result missing");
          return;
        }

        switch (static_cast<FileBrowserAction>(actionResult->action)) {
          case FileBrowserAction::Delete:
            promptDeleteBook(book);
            return;
          case FileBrowserAction::DeleteCache:
            startActivityForResult(
                std::make_unique<ConfirmationActivity>(
                    renderer, mappedInput, BookActions::confirmationHeading(StrId::STR_DELETE_CACHE), book.title),
                [this, book](const ActivityResult& confirmation) {
                  if (!confirmation.isCancelled) {
                    if (!BookActions::clearBookCache(book.path)) {
                      LOG_ERR("RBGA", "Failed to clear book cache for: %s", book.path.c_str());
                    } else {
                      pendingCacheDeletedFeedback = true;
                      cacheDeletedFeedbackShowTime = millis();
                    }
                  }
                  reloadAfterBookAction();
                });
            return;
          case FileBrowserAction::DeleteStats:
            startActivityForResult(
                std::make_unique<ConfirmationActivity>(
                    renderer, mappedInput, BookActions::confirmationHeading(StrId::STR_DELETE_BOOK_STATS), book.title),
                [this, book](const ActivityResult& confirmation) {
                  if (!confirmation.isCancelled) {
                    if (!BookActions::deleteBookStats(book.path)) {
                      LOG_ERR("RBGA", "Failed to delete book stats for: %s", book.path.c_str());
                    } else {
                      BookActions::drawToast(renderer, tr(STR_BOOK_STATS_DELETED));
                      delay(1000);
                    }
                  }
                  reloadAfterBookAction();
                });
            return;
          case FileBrowserAction::ResetReaderSettings:
            startActivityForResult(
                std::make_unique<ConfirmationActivity>(
                    renderer, mappedInput, BookActions::confirmationHeading(StrId::STR_RESET_BOOK_READER_SETTINGS),
                    book.title),
                [this, book](const ActivityResult& confirmation) {
                  if (!confirmation.isCancelled) {
                    if (!BookActions::resetBookReaderSettings(book.path)) {
                      LOG_ERR("RBGA", "Failed to reset reader settings for: %s", book.path.c_str());
                    } else {
                      BookActions::drawToast(renderer, tr(STR_BOOK_READER_SETTINGS_RESET));
                      delay(1000);
                    }
                  }
                  reloadAfterBookAction();
                });
            return;
          case FileBrowserAction::ToggleCompleted: {
            bool completed = false;
            if (BookActions::toggleBookCompleted(book.path, book.title, completed)) {
              BookActions::drawToast(renderer, completed ? tr(STR_MARKED_FINISHED) : tr(STR_MARKED_UNFINISHED));
              delay(1000);
            }
            reloadAfterBookAction();
            return;
          }
          case FileBrowserAction::EpubRenderMode: {
            const uint8_t currentIndex =
                BookActions::epubRenderModeDisplayIndex(EpubReaderActivity::loadBookRenderMode(book.path));
            startActivityForResult(
                std::make_unique<OptionSelectionActivity>(renderer, mappedInput, "RecentGridEpubRenderModeSelect",
                                                          StrId::STR_EPUB_RENDER_MODE,
                                                          BookActions::epubRenderModeOptions(), currentIndex),
                [this, book](const ActivityResult& selectionResult) {
                  if (!selectionResult.isCancelled) {
                    const auto* selection = std::get_if<OptionSelectionResult>(&selectionResult.data);
                    if (selection != nullptr &&
                        !EpubReaderActivity::saveBookRenderMode(
                            book.path, BookActions::epubRenderModeForDisplayIndex(selection->index))) {
                      LOG_ERR("RBGA", "Failed to save render mode for: %s", book.path.c_str());
                    }
                  }
                  reloadAfterBookAction();
                });
            return;
          }
          case FileBrowserAction::RemoveFromRecents:
            promptRemoveBook(book.path, book.title);
            return;
          case FileBrowserAction::SendNearby:
            activityManager.goToNearbyBookSend(book.path, false);
            return;
          case FileBrowserAction::PinFavorite:
          case FileBrowserAction::UnpinFavorite:
          case FileBrowserAction::SetSleepFolder:
          case FileBrowserAction::ClearSleepFolder:
          case FileBrowserAction::ViewBookmarks:
          case FileBrowserAction::ViewClippings:
          case FileBrowserAction::DeleteBookmarks:
          case FileBrowserAction::DeleteClippings:
            return;
        }
      });
}

void RecentBooksGridActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();
  const auto& metrics = UITheme::getInstance().getMetrics();

  const std::string title = headerTitle();
  if (mappedInput.hasTouchHardware()) {
    TouchHeaderBackButton::drawCompact(renderer, title.c_str());
  } else {
    CompactHeader::drawTitle(renderer, title.c_str());
  }
  const int contentTop = CompactHeader::contentTop(metrics);
  const int gridSpacing = metrics.verticalSpacing;
  const int rowSpacing = gridSpacing + 4;
  const int titleLineHeight = renderer.getLineHeight(UI_10_FONT_ID);
  const int tileHeight = COVER_HEIGHT + kCoverTitleGap + titleLineHeight;
  const int totalGridWidth = kGridColumns * COVER_WIDTH + (kGridColumns - 1) * gridSpacing;
  const int startXOffset = (pageWidth - totalGridWidth) / 2;

  const int totalBooks = static_cast<int>(recentBooks.size());
  const int totalPages = (totalBooks + BOOKS_PER_PAGE - 1) / BOOKS_PER_PAGE;
  const int currentPage = (totalBooks > 0) ? (selectorIndex / BOOKS_PER_PAGE) : 0;
  const int pageStart = currentPage * BOOKS_PER_PAGE;
  const int pageCount = std::min(BOOKS_PER_PAGE, totalBooks - pageStart);

  if (recentBooks.empty()) {
    const char* emptyLabel = showingUnsorted || !isAtLibraryRoot()
                                 ? tr(STR_NO_FILES_FOUND)
                                 : (section == LibrarySection::Books ? tr(STR_NO_BOOKS) : tr(STR_NO_COMICS));
    renderer.drawText(UI_10_FONT_ID, metrics.contentSidePadding, contentTop + 20, emptyLabel);
  } else {
    if (selectorIndex >= 0 && selectorIndex < static_cast<int>(recentBooks.size())) {
      const int titleLh = renderer.getLineHeight(UI_10_FONT_ID);
      // Center the title/progress row in the lane between the header bottom and the
      // grid top, rather than only within titleStripHeight, so it stays vertically
      // centered after the grid was nudged up.
      const int headerBottomY = CompactHeader::headerBottomY(metrics);
      const int gridTopY = contentTop + kTitleStripHeight + kTitleGridGap;
      const int titleY = headerBottomY + (gridTopY - headerBottomY - titleLh) / 2;
      const auto& selectedBook = recentBooks[selectorIndex];
      const bool hasProgress = selectedBook.progressLoaded && RecentBookProgress::hasPercent(selectedBook.progress);
      const std::string progressLabel = hasProgress ? RecentBookProgress::formatPercent(selectedBook.progress) : "";

      const int progressIconSize = hasProgress ? std::max(8, titleLh - 2) : 0;
      const char* progressSeparator = "  |   ";
      const int separatorWidth =
          hasProgress ? renderer.getTextWidth(UI_10_FONT_ID, progressSeparator, EpdFontFamily::REGULAR) : 0;
      const int progressWidth =
          hasProgress ? renderer.getTextWidth(UI_10_FONT_ID, progressLabel.c_str(), EpdFontFamily::REGULAR) : 0;
      const int progressIconGap = hasProgress ? renderer.getTextWidth(UI_10_FONT_ID, "  ", EpdFontFamily::REGULAR) : 0;
      const int progressSuffixWidth =
          hasProgress ? separatorWidth + progressWidth + progressIconGap + progressIconSize : 0;
      const int titleMaxWidth = std::max(0, totalGridWidth - progressSuffixWidth);
      const std::string truncTitle =
          renderer.truncatedText(UI_10_FONT_ID, selectedBook.book.title.c_str(), titleMaxWidth, EpdFontFamily::REGULAR);
      renderer.drawText(UI_10_FONT_ID, startXOffset, titleY, truncTitle.c_str(), true, EpdFontFamily::REGULAR);
      if (hasProgress) {
        const int titleWidth = renderer.getTextWidth(UI_10_FONT_ID, truncTitle.c_str(), EpdFontFamily::REGULAR);
        int progressX = startXOffset + titleWidth;
        progressX = std::min(progressX, startXOffset + totalGridWidth - progressSuffixWidth);
        renderer.drawText(UI_10_FONT_ID, progressX, titleY, progressSeparator, true, EpdFontFamily::REGULAR);
        progressX += separatorWidth;
        renderer.drawText(UI_10_FONT_ID, progressX, titleY, progressLabel.c_str(), true, EpdFontFamily::REGULAR);
        const int iconX = progressX + progressWidth + progressIconGap;
        const int iconY = titleY + (titleLh - progressIconSize) / 2;
        drawInlineProgressCircle(renderer, iconX, iconY, progressIconSize, selectedBook.progress);
      }
    }

    for (int i = 0; i < pageCount; ++i) {
      const int bookIdx = pageStart + i;
      const int col = i % kGridColumns;
      const int row = i / kGridColumns;
      const int x = startXOffset + col * (COVER_WIDTH + gridSpacing);
      const int y = contentTop + kTitleStripHeight + kTitleGridGap + row * (tileHeight + rowSpacing);

      const int bx = x;
      const int by = y;
      constexpr int bw = COVER_WIDTH;
      constexpr int bh = COVER_HEIGHT;
      const bool selected = bookIdx == selectorIndex;
      if (selected) {
        renderer.fillRoundedRect(bx - kSelectionOuterInset, by - kSelectionOuterInset, bw + kSelectionOuterInset * 2,
                                 tileHeight + kSelectionOuterInset * 2, kCoverCornerRadius + kSelectionOuterInset,
                                 Color::LightGray);
        renderer.drawRoundedRect(bx - kSelectionOuterInset, by - kSelectionOuterInset, bw + kSelectionOuterInset * 2,
                                 tileHeight + kSelectionOuterInset * 2, 2, kCoverCornerRadius + kSelectionOuterInset,
                                 true);
      }
      bool drawn = false;
      const BookState& state = recentBooks[bookIdx];
      const std::string thumbPath =
          state.isDirectory || state.book.coverBmpPath.empty()
              ? ""
              : UITheme::getCoverThumbPath(state.book.coverBmpPath, COVER_WIDTH, COVER_HEIGHT);
      if (state.isDirectory) {
        renderer.fillRoundedRect(bx, by, bw, bh, kCoverCornerRadius, Color::White);
        renderer.drawRoundedRect(bx, by, bw, bh, 2, kCoverCornerRadius, true);
        drawLucideIcon(renderer, icon_folder_32, bx + (bw - 32) / 2, by + (bh - 32) / 2);
        drawn = true;
      } else if (!thumbPath.empty() && Storage.exists(thumbPath.c_str())) {
        FsFile file;
        if (Storage.openFileForRead("RBGA", thumbPath, file)) {
          Bitmap bmp(file);
          if (bmp.parseHeaders() == BmpReaderError::Ok && bmp.getWidth() > 0 && bmp.getHeight() > 0) {
            float cropX = 0.0f;
            float cropY = 0.0f;
            calculateCoverFillCrop(bmp, cropX, cropY);
            renderer.fillRoundedRect(bx, by, bw, bh, kCoverCornerRadius, Color::White);
            renderer.drawBitmap(bmp, bx, by, bw, bh, cropX, cropY);
            renderer.maskRoundedRectOutsideCorners(bx, by, bw, bh, kCoverCornerRadius, Color::White);
            renderer.drawRoundedRect(bx, by, bw, bh, 2, kCoverCornerRadius, true);
            drawn = true;
          }
          file.close();
        }
      }
      if (!drawn) {
        renderer.fillRoundedRect(bx, by, bw, bh, kCoverCornerRadius, Color::White);
        renderer.drawRoundedRect(bx, by, bw, bh, 2, kCoverCornerRadius, true);
        drawLucideIcon(renderer, icon_book_marked_32, bx + (bw - 32) / 2, by + (bh - 32) / 2);
      }

      const std::string& bookTitle = recentBooks[bookIdx].book.title;
      const std::string visibleTitle = renderer.truncatedText(
          UI_10_FONT_ID, bookTitle.empty() ? recentBooks[bookIdx].book.path.c_str() : bookTitle.c_str(),
          bw + kSelectionPadding * 2, selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
      const int titleWidth = renderer.getTextWidth(UI_10_FONT_ID, visibleTitle.c_str(),
                                                   selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
      renderer.drawText(UI_10_FONT_ID, bx + (bw - titleWidth) / 2, by + bh + kCoverTitleGap, visibleTitle.c_str(), true,
                        selected ? EpdFontFamily::BOLD : EpdFontFamily::REGULAR);
    }

    if (shelfSize > MAX_LIBRARY_BOOKS) {
      char pages[32];
      snprintf(pages, sizeof(pages), "%d / %d", windowStart / BOOKS_PER_PAGE + currentPage + 1,
               (shelfSize + BOOKS_PER_PAGE - 1) / BOOKS_PER_PAGE);
      renderer.drawText(UI_10_FONT_ID, (pageWidth - renderer.getTextWidth(UI_10_FONT_ID, pages)) / 2,
                        pageHeight - metrics.buttonHintsHeight - renderer.getLineHeight(UI_10_FONT_ID), pages);
    } else if (totalPages > 1) {
      constexpr int dotSize = 8;
      constexpr int dotSpacing = 6;
      const int totalDotWidth = totalPages * dotSize + (totalPages - 1) * dotSpacing;
      const int dotsStartX = (pageWidth - totalDotWidth) / 2;
      const int dotY = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing - 4;
      for (int p = 0; p < totalPages; p++) {
        const int dx = dotsStartX + p * (dotSize + dotSpacing);
        if (p == currentPage) {
          renderer.fillRect(dx, dotY, dotSize, dotSize, true);
        } else {
          renderer.drawRect(dx, dotY, dotSize, dotSize, true);
        }
      }
    }
  }

  // The four physical hint slots are already occupied; Up/Down still navigate
  // the grid but are not rendered in this compact hint bar.
  const auto labels = mappedInput.mapLabels(isAtLibraryRoot() ? tr(STR_HOME) : tr(STR_BACK), tr(STR_OPEN),
                                            tr(STR_DIR_LEFT), tr(STR_DIR_RIGHT));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  if (pendingCacheDeletedFeedback) {
    GUI.drawPopup(renderer, tr(STR_BOOK_CACHE_DELETED));
  }

  renderer.displayBuffer();

  if (!recentBooks.empty() && loadedPageStart != pageStart) {
    loadPageCovers(pageStart);
  }
}
