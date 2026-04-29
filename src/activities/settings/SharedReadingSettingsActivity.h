#pragma once

#include "activities/Activity.h"
#include "util/ButtonNavigator.h"

// Submenu for Shared Reading: enable/disable, manage the pair code, regenerate
// it, clear cached peer status.
class SharedReadingSettingsActivity final : public Activity {
 public:
  explicit SharedReadingSettingsActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("SharedReadingSettings", renderer, mappedInput) {}

  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;

 private:
  ButtonNavigator buttonNavigator;
  size_t selectedIndex = 0;

  void handleSelection();
};
