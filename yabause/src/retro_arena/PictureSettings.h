#pragma once

#include <array>

class Preference;

struct PictureControl {
  const char *key;
  const char *label;
  int minimum;
  int maximum;
  int step;
  int neutral;
  const char *suffix;
};

constexpr int PictureControlCount = 6;
using PictureValues = std::array<int, PictureControlCount>;

extern const std::array<PictureControl, PictureControlCount> picture_controls;
PictureValues ReadPictureSettings(Preference &preference);
void ApplyPictureSettings(const PictureValues &values);
