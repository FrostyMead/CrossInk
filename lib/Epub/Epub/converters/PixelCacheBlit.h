#pragma once

#include <GfxRenderer.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>

namespace epub_pixel_cache {

// Clamp an image's logical (row, col) range to the active horizontal physical
// strip [stripY0, stripY0 + stripRows). Landscape strips partition rows;
// Portrait strips partition columns because physical Y maps to logical X.
// Returns false when the image does not intersect the strip.
inline bool clampCachedRangeToStrip(const GfxRenderer::Orientation orientation, const int displayHeight,
                                    const int imageX, const int imageY, const int stripY0, const int stripRows,
                                    int& rowStart, int& rowEnd, int& colStart, int& colEnd) {
  const int stripY1 = stripY0 + stripRows;
  switch (orientation) {
    case GfxRenderer::LandscapeCounterClockwise: {
      const int stripRowStart = stripY0 - imageY;
      const int stripRowEnd = stripY1 - imageY;
      if (rowStart < stripRowStart) rowStart = stripRowStart;
      if (rowEnd > stripRowEnd) rowEnd = stripRowEnd;
      break;
    }
    case GfxRenderer::LandscapeClockwise: {
      const int stripRowStart = (displayHeight - stripY1) - imageY;
      const int stripRowEnd = (displayHeight - stripY0) - imageY;
      if (rowStart < stripRowStart) rowStart = stripRowStart;
      if (rowEnd > stripRowEnd) rowEnd = stripRowEnd;
      break;
    }
    case GfxRenderer::Portrait: {
      const int stripColStart = (displayHeight - stripY1) - imageX;
      const int stripColEnd = (displayHeight - stripY0) - imageX;
      if (colStart < stripColStart) colStart = stripColStart;
      if (colEnd > stripColEnd) colEnd = stripColEnd;
      break;
    }
    case GfxRenderer::PortraitInverted: {
      const int stripColStart = stripY0 - imageX;
      const int stripColEnd = stripY1 - imageX;
      if (colStart < stripColStart) colStart = stripColStart;
      if (colEnd > stripColEnd) colEnd = stripColEnd;
      break;
    }
    default:
      break;
  }
  return rowStart < rowEnd && colStart < colEnd;
}

namespace detail {

inline uint8_t readPackedPixel(const uint8_t* rowBuffer, const int col) {
  return static_cast<uint8_t>((rowBuffer[col >> 2] >> (6 - ((col & 3) << 1))) & 0x03U);
}

// Bitmasks at positions 6, 4, 2, 0 (0x55) for the 4 pixels packed MSB-first in a .pxc byte.
inline uint8_t bwActiveMask4(const uint8_t packed) {
  // pixel < 3 <=> !(b1 && b0)
  return static_cast<uint8_t>((~(packed & (packed >> 1))) & 0x55U);
}

inline uint8_t msbActiveMask4(const uint8_t packed) {
  // pixel == 1 || pixel == 2 <=> b1 ^ b0
  return static_cast<uint8_t>((packed ^ (packed >> 1)) & 0x55U);
}

inline uint8_t lsbActiveMask4(const uint8_t packed) {
  // pixel == 1 <=> (!b1) && b0
  return static_cast<uint8_t>((~(packed >> 1)) & packed & 0x55U);
}

template <GfxRenderer::RenderMode Mode, bool AscendingY>
inline void blitPortraitRowSingle(uint8_t* fb, const int displayWidth, const int displayHeight,
                                  const int displayWidthBytes, const int originY, const int clipRows,
                                  const uint8_t* rowBuffer, const int destY, const int imageX, int colStart,
                                  int colEnd) {
  const int phyX = AscendingY ? (displayWidth - 1 - destY) : destY;
  if (static_cast<unsigned>(phyX) >= static_cast<unsigned>(displayWidth)) {
    return;
  }

  if constexpr (!AscendingY) {
    // Portrait: phyY = (displayHeight - 1) - (imageX + col)
    const int stripColStart = (displayHeight - originY - clipRows) - imageX;
    const int stripColEnd = (displayHeight - originY) - imageX;
    if (colStart < stripColStart) colStart = stripColStart;
    if (colEnd > stripColEnd) colEnd = stripColEnd;
  } else {
    // PortraitInverted: phyY = imageX + col
    const int stripColStart = originY - imageX;
    const int stripColEnd = (originY + clipRows) - imageX;
    if (colStart < stripColStart) colStart = stripColStart;
    if (colEnd > stripColEnd) colEnd = stripColEnd;
  }
  if (colStart >= colEnd) {
    return;
  }

  const size_t byteCol = static_cast<size_t>(phyX >> 3);
  const uint8_t bitMask = static_cast<uint8_t>(1U << (7 - (phyX & 7)));
  const uint8_t clearMask = static_cast<uint8_t>(~bitMask);
  const int startSy =
      AscendingY ? ((imageX + colStart) - originY) : ((displayHeight - 1 - originY) - (imageX + colStart));
  const ptrdiff_t step =
      AscendingY ? static_cast<ptrdiff_t>(displayWidthBytes) : -static_cast<ptrdiff_t>(displayWidthBytes);
  const ptrdiff_t step4 = step * 4;
  ptrdiff_t offset =
      static_cast<ptrdiff_t>(startSy) * static_cast<ptrdiff_t>(displayWidthBytes) + static_cast<ptrdiff_t>(byteCol);

  auto applyPixel = [&](const uint8_t pixelValue) {
    if constexpr (Mode == GfxRenderer::BW) {
      if (pixelValue < 3) fb[offset] &= clearMask;
    } else if constexpr (Mode == GfxRenderer::GRAYSCALE_MSB) {
      if (pixelValue == 1 || pixelValue == 2) fb[offset] |= bitMask;
    } else {
      if (pixelValue == 1) fb[offset] |= bitMask;
    }
    offset += step;
  };

  int col = colStart;
  while (col < colEnd && (col & 3) != 0) {
    applyPixel(readPackedPixel(rowBuffer, col));
    ++col;
  }

  for (; col + 4 <= colEnd; col += 4) {
    const uint8_t packed = rowBuffer[col >> 2];
    if constexpr (Mode == GfxRenderer::BW) {
      if (packed == 0xFFU) {
        offset += step4;
        continue;
      }
      if (packed == 0x00U) {
        fb[offset] &= clearMask;
        offset += step;
        fb[offset] &= clearMask;
        offset += step;
        fb[offset] &= clearMask;
        offset += step;
        fb[offset] &= clearMask;
        offset += step;
        continue;
      }
      const uint8_t mask = bwActiveMask4(packed);
      if (mask & 0x40U) fb[offset] &= clearMask;
      offset += step;
      if (mask & 0x10U) fb[offset] &= clearMask;
      offset += step;
      if (mask & 0x04U) fb[offset] &= clearMask;
      offset += step;
      if (mask & 0x01U) fb[offset] &= clearMask;
      offset += step;
    } else if constexpr (Mode == GfxRenderer::GRAYSCALE_MSB) {
      const uint8_t mask = msbActiveMask4(packed);
      if (mask == 0) {
        offset += step4;
        continue;
      }
      if (mask & 0x40U) fb[offset] |= bitMask;
      offset += step;
      if (mask & 0x10U) fb[offset] |= bitMask;
      offset += step;
      if (mask & 0x04U) fb[offset] |= bitMask;
      offset += step;
      if (mask & 0x01U) fb[offset] |= bitMask;
      offset += step;
    } else {
      const uint8_t mask = lsbActiveMask4(packed);
      if (mask == 0) {
        offset += step4;
        continue;
      }
      if (mask & 0x40U) fb[offset] |= bitMask;
      offset += step;
      if (mask & 0x10U) fb[offset] |= bitMask;
      offset += step;
      if (mask & 0x04U) fb[offset] |= bitMask;
      offset += step;
      if (mask & 0x01U) fb[offset] |= bitMask;
      offset += step;
    }
  }

  while (col < colEnd) {
    applyPixel(readPackedPixel(rowBuffer, col));
    ++col;
  }
}

template <GfxRenderer::RenderMode Mode, bool AscendingX>
inline void blitLandscapeRowSingle(uint8_t* fb, const int displayWidth, const int displayHeight,
                                   const int displayWidthBytes, const int originY, const int clipRows,
                                   const uint8_t* rowBuffer, const int destY, const int imageX, const int colStart,
                                   const int colEnd) {
  const int phyY = AscendingX ? destY : (displayHeight - 1 - destY);
  const int sy = phyY - originY;
  if (static_cast<unsigned>(sy) >= static_cast<unsigned>(clipRows) || colStart >= colEnd) {
    return;
  }

  uint8_t* const dstRow = fb + static_cast<size_t>(sy) * static_cast<size_t>(displayWidthBytes);

  auto applyAt = [&](const int col, const uint8_t pixelValue) {
    const int phyX = AscendingX ? (imageX + col) : ((displayWidth - 1) - (imageX + col));
    const uint8_t bitMask = static_cast<uint8_t>(1U << (7 - (phyX & 7)));
    if constexpr (Mode == GfxRenderer::BW) {
      if (pixelValue < 3) dstRow[phyX >> 3] &= static_cast<uint8_t>(~bitMask);
    } else if constexpr (Mode == GfxRenderer::GRAYSCALE_MSB) {
      if (pixelValue == 1 || pixelValue == 2) dstRow[phyX >> 3] |= bitMask;
    } else {
      if (pixelValue == 1) dstRow[phyX >> 3] |= bitMask;
    }
  };

  auto applyMaskPixel = [&](const int col) {
    const int phyX = AscendingX ? (imageX + col) : ((displayWidth - 1) - (imageX + col));
    const uint8_t bitMask = static_cast<uint8_t>(1U << (7 - (phyX & 7)));
    if constexpr (Mode == GfxRenderer::BW) {
      dstRow[phyX >> 3] &= static_cast<uint8_t>(~bitMask);
    } else {
      dstRow[phyX >> 3] |= bitMask;
    }
  };

  int col = colStart;
  while (col < colEnd && (col & 3) != 0) {
    applyAt(col, readPackedPixel(rowBuffer, col));
    ++col;
  }

  for (; col + 4 <= colEnd; col += 4) {
    const uint8_t packed = rowBuffer[col >> 2];
    uint8_t mask;
    if constexpr (Mode == GfxRenderer::BW) {
      if (packed == 0xFFU) continue;
      mask = bwActiveMask4(packed);
    } else if constexpr (Mode == GfxRenderer::GRAYSCALE_MSB) {
      mask = msbActiveMask4(packed);
    } else {
      mask = lsbActiveMask4(packed);
    }
    if (mask == 0) continue;
    if (mask & 0x40U) applyMaskPixel(col);
    if (mask & 0x10U) applyMaskPixel(col + 1);
    if (mask & 0x04U) applyMaskPixel(col + 2);
    if (mask & 0x01U) applyMaskPixel(col + 3);
  }

  while (col < colEnd) {
    applyAt(col, readPackedPixel(rowBuffer, col));
    ++col;
  }
}

template <bool AscendingY>
inline void blitPortraitRowDualGrayscale(uint8_t* lsbBuf, uint8_t* msbBuf, const int displayWidth,
                                         const int displayHeight, const int displayWidthBytes, const int originY,
                                         const int clipRows, const uint8_t* rowBuffer, const int destY,
                                         const int imageX, int colStart, int colEnd) {
  const int phyX = AscendingY ? (displayWidth - 1 - destY) : destY;
  if (static_cast<unsigned>(phyX) >= static_cast<unsigned>(displayWidth)) {
    return;
  }

  if constexpr (!AscendingY) {
    const int stripColStart = (displayHeight - originY - clipRows) - imageX;
    const int stripColEnd = (displayHeight - originY) - imageX;
    if (colStart < stripColStart) colStart = stripColStart;
    if (colEnd > stripColEnd) colEnd = stripColEnd;
  } else {
    const int stripColStart = originY - imageX;
    const int stripColEnd = (originY + clipRows) - imageX;
    if (colStart < stripColStart) colStart = stripColStart;
    if (colEnd > stripColEnd) colEnd = stripColEnd;
  }
  if (colStart >= colEnd) {
    return;
  }

  const size_t byteCol = static_cast<size_t>(phyX >> 3);
  const uint8_t bitMask = static_cast<uint8_t>(1U << (7 - (phyX & 7)));
  const int startSy =
      AscendingY ? ((imageX + colStart) - originY) : ((displayHeight - 1 - originY) - (imageX + colStart));
  const ptrdiff_t step =
      AscendingY ? static_cast<ptrdiff_t>(displayWidthBytes) : -static_cast<ptrdiff_t>(displayWidthBytes);
  const ptrdiff_t step4 = step * 4;
  ptrdiff_t offset =
      static_cast<ptrdiff_t>(startSy) * static_cast<ptrdiff_t>(displayWidthBytes) + static_cast<ptrdiff_t>(byteCol);

  auto applyPixel = [&](const uint8_t pixelValue) {
    if (pixelValue == 1) {
      msbBuf[offset] |= bitMask;
      lsbBuf[offset] |= bitMask;
    } else if (pixelValue == 2) {
      msbBuf[offset] |= bitMask;
    }
    offset += step;
  };

  int col = colStart;
  while (col < colEnd && (col & 3) != 0) {
    applyPixel(readPackedPixel(rowBuffer, col));
    ++col;
  }

  for (; col + 4 <= colEnd; col += 4) {
    const uint8_t packed = rowBuffer[col >> 2];
    const uint8_t msbMask = msbActiveMask4(packed);
    if (msbMask == 0) {
      offset += step4;
      continue;
    }
    const uint8_t lsbMask = lsbActiveMask4(packed);
    if (msbMask & 0x40U) {
      msbBuf[offset] |= bitMask;
      if (lsbMask & 0x40U) lsbBuf[offset] |= bitMask;
    }
    offset += step;
    if (msbMask & 0x10U) {
      msbBuf[offset] |= bitMask;
      if (lsbMask & 0x10U) lsbBuf[offset] |= bitMask;
    }
    offset += step;
    if (msbMask & 0x04U) {
      msbBuf[offset] |= bitMask;
      if (lsbMask & 0x04U) lsbBuf[offset] |= bitMask;
    }
    offset += step;
    if (msbMask & 0x01U) {
      msbBuf[offset] |= bitMask;
      if (lsbMask & 0x01U) lsbBuf[offset] |= bitMask;
    }
    offset += step;
  }

  while (col < colEnd) {
    applyPixel(readPackedPixel(rowBuffer, col));
    ++col;
  }
}

template <bool AscendingX>
inline void blitLandscapeRowDualGrayscale(uint8_t* lsbBuf, uint8_t* msbBuf, const int displayWidth,
                                          const int displayHeight, const int displayWidthBytes, const int originY,
                                          const int clipRows, const uint8_t* rowBuffer, const int destY,
                                          const int imageX, const int colStart, const int colEnd) {
  const int phyY = AscendingX ? destY : (displayHeight - 1 - destY);
  const int sy = phyY - originY;
  if (static_cast<unsigned>(sy) >= static_cast<unsigned>(clipRows) || colStart >= colEnd) {
    return;
  }

  const size_t rowOffset = static_cast<size_t>(sy) * static_cast<size_t>(displayWidthBytes);
  uint8_t* const lsbRow = lsbBuf + rowOffset;
  uint8_t* const msbRow = msbBuf + rowOffset;

  auto applyPixel = [&](const int col, const uint8_t pixelValue) {
    if (pixelValue != 1 && pixelValue != 2) return;
    const int phyX = AscendingX ? (imageX + col) : ((displayWidth - 1) - (imageX + col));
    const size_t byteIdx = static_cast<size_t>(phyX >> 3);
    const uint8_t bitMask = static_cast<uint8_t>(1U << (7 - (phyX & 7)));
    msbRow[byteIdx] |= bitMask;
    if (pixelValue == 1) {
      lsbRow[byteIdx] |= bitMask;
    }
  };

  auto applyMaskPixel = [&](const int col, const bool writeLsb) {
    const int phyX = AscendingX ? (imageX + col) : ((displayWidth - 1) - (imageX + col));
    const size_t byteIdx = static_cast<size_t>(phyX >> 3);
    const uint8_t bitMask = static_cast<uint8_t>(1U << (7 - (phyX & 7)));
    msbRow[byteIdx] |= bitMask;
    if (writeLsb) {
      lsbRow[byteIdx] |= bitMask;
    }
  };

  int col = colStart;
  while (col < colEnd && (col & 3) != 0) {
    applyPixel(col, readPackedPixel(rowBuffer, col));
    ++col;
  }

  for (; col + 4 <= colEnd; col += 4) {
    const uint8_t packed = rowBuffer[col >> 2];
    const uint8_t msbMask = msbActiveMask4(packed);
    if (msbMask == 0) continue;
    const uint8_t lsbMask = lsbActiveMask4(packed);
    if (msbMask & 0x40U) applyMaskPixel(col, (lsbMask & 0x40U) != 0);
    if (msbMask & 0x10U) applyMaskPixel(col + 1, (lsbMask & 0x10U) != 0);
    if (msbMask & 0x04U) applyMaskPixel(col + 2, (lsbMask & 0x04U) != 0);
    if (msbMask & 0x01U) applyMaskPixel(col + 3, (lsbMask & 0x01U) != 0);
  }

  while (col < colEnd) {
    applyPixel(col, readPackedPixel(rowBuffer, col));
    ++col;
  }
}

}  // namespace detail

inline void blitCachedRowSinglePlane(const GfxRenderer::Orientation orientation, const GfxRenderer::RenderMode mode,
                                     uint8_t* fb, const int displayWidth, const int displayHeight,
                                     const int displayWidthBytes, const int originY, const int clipRows,
                                     const uint8_t* rowBuffer, const int destY, const int imageX, const int colStart,
                                     const int colEnd) {
  if (!fb || !rowBuffer || colStart >= colEnd || clipRows <= 0) {
    return;
  }

  switch (orientation) {
    case GfxRenderer::Portrait:
      switch (mode) {
        case GfxRenderer::BW:
          detail::blitPortraitRowSingle<GfxRenderer::BW, false>(fb, displayWidth, displayHeight, displayWidthBytes,
                                                                originY, clipRows, rowBuffer, destY, imageX, colStart,
                                                                colEnd);
          return;
        case GfxRenderer::GRAYSCALE_MSB:
          detail::blitPortraitRowSingle<GfxRenderer::GRAYSCALE_MSB, false>(fb, displayWidth, displayHeight,
                                                                           displayWidthBytes, originY, clipRows,
                                                                           rowBuffer, destY, imageX, colStart, colEnd);
          return;
        case GfxRenderer::GRAYSCALE_LSB:
          detail::blitPortraitRowSingle<GfxRenderer::GRAYSCALE_LSB, false>(fb, displayWidth, displayHeight,
                                                                           displayWidthBytes, originY, clipRows,
                                                                           rowBuffer, destY, imageX, colStart, colEnd);
          return;
      }
      return;
    case GfxRenderer::PortraitInverted:
      switch (mode) {
        case GfxRenderer::BW:
          detail::blitPortraitRowSingle<GfxRenderer::BW, true>(fb, displayWidth, displayHeight, displayWidthBytes,
                                                               originY, clipRows, rowBuffer, destY, imageX, colStart,
                                                               colEnd);
          return;
        case GfxRenderer::GRAYSCALE_MSB:
          detail::blitPortraitRowSingle<GfxRenderer::GRAYSCALE_MSB, true>(fb, displayWidth, displayHeight,
                                                                          displayWidthBytes, originY, clipRows,
                                                                          rowBuffer, destY, imageX, colStart, colEnd);
          return;
        case GfxRenderer::GRAYSCALE_LSB:
          detail::blitPortraitRowSingle<GfxRenderer::GRAYSCALE_LSB, true>(fb, displayWidth, displayHeight,
                                                                          displayWidthBytes, originY, clipRows,
                                                                          rowBuffer, destY, imageX, colStart, colEnd);
          return;
      }
      return;
    case GfxRenderer::LandscapeClockwise:
      switch (mode) {
        case GfxRenderer::BW:
          detail::blitLandscapeRowSingle<GfxRenderer::BW, false>(fb, displayWidth, displayHeight, displayWidthBytes,
                                                                 originY, clipRows, rowBuffer, destY, imageX, colStart,
                                                                 colEnd);
          return;
        case GfxRenderer::GRAYSCALE_MSB:
          detail::blitLandscapeRowSingle<GfxRenderer::GRAYSCALE_MSB, false>(fb, displayWidth, displayHeight,
                                                                            displayWidthBytes, originY, clipRows,
                                                                            rowBuffer, destY, imageX, colStart, colEnd);
          return;
        case GfxRenderer::GRAYSCALE_LSB:
          detail::blitLandscapeRowSingle<GfxRenderer::GRAYSCALE_LSB, false>(fb, displayWidth, displayHeight,
                                                                            displayWidthBytes, originY, clipRows,
                                                                            rowBuffer, destY, imageX, colStart, colEnd);
          return;
      }
      return;
    case GfxRenderer::LandscapeCounterClockwise:
    default:
      switch (mode) {
        case GfxRenderer::BW:
          detail::blitLandscapeRowSingle<GfxRenderer::BW, true>(fb, displayWidth, displayHeight, displayWidthBytes,
                                                                originY, clipRows, rowBuffer, destY, imageX, colStart,
                                                                colEnd);
          return;
        case GfxRenderer::GRAYSCALE_MSB:
          detail::blitLandscapeRowSingle<GfxRenderer::GRAYSCALE_MSB, true>(fb, displayWidth, displayHeight,
                                                                           displayWidthBytes, originY, clipRows,
                                                                           rowBuffer, destY, imageX, colStart, colEnd);
          return;
        case GfxRenderer::GRAYSCALE_LSB:
          detail::blitLandscapeRowSingle<GfxRenderer::GRAYSCALE_LSB, true>(fb, displayWidth, displayHeight,
                                                                           displayWidthBytes, originY, clipRows,
                                                                           rowBuffer, destY, imageX, colStart, colEnd);
          return;
      }
      return;
  }
}

inline void blitCachedRowDualGrayscale(const GfxRenderer::Orientation orientation, uint8_t* lsbBuf, uint8_t* msbBuf,
                                       const int displayWidth, const int displayHeight, const int displayWidthBytes,
                                       const int originY, const int clipRows, const uint8_t* rowBuffer, const int destY,
                                       const int imageX, const int colStart, const int colEnd) {
  if (!lsbBuf || !msbBuf || !rowBuffer || colStart >= colEnd || clipRows <= 0) {
    return;
  }

  switch (orientation) {
    case GfxRenderer::Portrait:
      detail::blitPortraitRowDualGrayscale<false>(lsbBuf, msbBuf, displayWidth, displayHeight, displayWidthBytes,
                                                  originY, clipRows, rowBuffer, destY, imageX, colStart, colEnd);
      return;
    case GfxRenderer::PortraitInverted:
      detail::blitPortraitRowDualGrayscale<true>(lsbBuf, msbBuf, displayWidth, displayHeight, displayWidthBytes,
                                                 originY, clipRows, rowBuffer, destY, imageX, colStart, colEnd);
      return;
    case GfxRenderer::LandscapeClockwise:
      detail::blitLandscapeRowDualGrayscale<false>(lsbBuf, msbBuf, displayWidth, displayHeight, displayWidthBytes,
                                                   originY, clipRows, rowBuffer, destY, imageX, colStart, colEnd);
      return;
    case GfxRenderer::LandscapeCounterClockwise:
    default:
      detail::blitLandscapeRowDualGrayscale<true>(lsbBuf, msbBuf, displayWidth, displayHeight, displayWidthBytes,
                                                  originY, clipRows, rowBuffer, destY, imageX, colStart, colEnd);
      return;
  }
}

}  // namespace epub_pixel_cache
