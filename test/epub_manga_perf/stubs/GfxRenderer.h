#pragma once
#include <HalDisplay.h>

#include <cstdint>

class GfxRenderer {
 public:
  enum RenderMode { BW, GRAYSCALE_LSB, GRAYSCALE_MSB };
  enum Orientation { Portrait, LandscapeClockwise, PortraitInverted, LandscapeCounterClockwise };

  uint8_t* writeTarget = nullptr;
  int writeOriginY = 0;
  int writeRows = 0;
  RenderMode renderMode = BW;
  Orientation orientation = Portrait;
  int displayWidth = 792;
  int displayHeight = 528;
  uint16_t displayWidthBytes = 99;

  uint8_t* getWriteTarget() const { return writeTarget; }
  int getWriteOriginY() const { return writeOriginY; }
  int getWriteRows() const { return writeRows; }
  RenderMode getRenderMode() const { return renderMode; }
  Orientation getOrientation() const { return orientation; }
  int getDisplayWidth() const { return displayWidth; }
  int getDisplayHeight() const { return displayHeight; }
  uint16_t getDisplayWidthBytes() const { return displayWidthBytes; }
};
