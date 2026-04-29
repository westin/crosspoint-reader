#include "SharedReadingSettingsActivity.h"

#include <GfxRenderer.h>
#include <I18n.h>

#include <cctype>
#include <cstring>
#include <string>

#include "CrossPointSettings.h"
#include "MappedInputManager.h"
#include "activities/util/KeyboardEntryActivity.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/SharedReadingClient.h"

namespace {
constexpr int MENU_ITEMS = 4;

enum MenuIndex {
  IDX_ENABLED = 0,
  IDX_PAIR_CODE = 1,
  IDX_REGENERATE = 2,
  IDX_CLEAR_PEER = 3,
};

const StrId menuNames[MENU_ITEMS] = {StrId::STR_SHARED_READING, StrId::STR_SHARED_READING_PAIR_CODE,
                                     StrId::STR_SHARED_READING_REGENERATE, StrId::STR_SHARED_READING_CLEAR_PEER};

// Normalize user-entered pair code to uppercase, drop characters outside the
// canonical [A-HJ-NP-Z2-9] alphabet (no ambiguous 0/O/1/I), truncate to 6.
std::string normalizePairCode(const std::string& in) {
  std::string out;
  out.reserve(6);
  for (char raw : in) {
    char c = static_cast<char>(toupper(static_cast<unsigned char>(raw)));
    const bool inAlphabet = (c >= 'A' && c <= 'Z' && c != 'I' && c != 'O') || (c >= '2' && c <= '9');
    if (!inAlphabet) continue;
    out += c;
    if (out.size() == 6) break;
  }
  return out;
}
}  // namespace

void SharedReadingSettingsActivity::onEnter() {
  Activity::onEnter();
  selectedIndex = 0;
  requestUpdate();
}

void SharedReadingSettingsActivity::onExit() {
  Activity::onExit();
  // Persist any toggle / code change made in this submenu.
  SETTINGS.saveToFile();
}

void SharedReadingSettingsActivity::loop() {
  if (mappedInput.wasPressed(MappedInputManager::Button::Back)) {
    finish();
    return;
  }

  if (mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
    handleSelection();
    return;
  }

  buttonNavigator.onNext([this] {
    selectedIndex = (selectedIndex + 1) % MENU_ITEMS;
    requestUpdate();
  });

  buttonNavigator.onPrevious([this] {
    selectedIndex = (selectedIndex + MENU_ITEMS - 1) % MENU_ITEMS;
    requestUpdate();
  });
}

void SharedReadingSettingsActivity::handleSelection() {
  switch (selectedIndex) {
    case IDX_ENABLED:
      SETTINGS.sharedReadingEnabled = SETTINGS.sharedReadingEnabled ? 0 : 1;
      // If turning on for the first time and there's no pair code yet, seed
      // a fresh one so the user has something readable to share.
      if (SETTINGS.sharedReadingEnabled && SETTINGS.sharedReadingPairCode[0] == '\0') {
        char tmp[7];
        SharedReadingClient::regeneratePairCode(tmp);
      }
      SETTINGS.saveToFile();
      requestUpdate();
      break;

    case IDX_PAIR_CODE: {
      startActivityForResult(
          std::make_unique<KeyboardEntryActivity>(renderer, mappedInput, tr(STR_SHARED_READING_PAIR_CODE),
                                                  std::string(SETTINGS.sharedReadingPairCode), 6, InputType::Text),
          [this](const ActivityResult& result) {
            if (result.isCancelled) return;
            const auto& kb = std::get<KeyboardResult>(result.data);
            const std::string normalized = normalizePairCode(kb.text);
            if (normalized.empty()) return;
            // If the new code differs from what we had, the trusted peer id is
            // no longer meaningful. Drop the cache so we re-handshake.
            if (normalized != SETTINGS.sharedReadingPairCode) {
              strncpy(SETTINGS.sharedReadingPairCode, normalized.c_str(),
                      sizeof(SETTINGS.sharedReadingPairCode) - 1);
              SETTINGS.sharedReadingPairCode[sizeof(SETTINGS.sharedReadingPairCode) - 1] = '\0';
              SharedReadingClient::clearPeerCache();
              SETTINGS.saveToFile();
            }
          });
      break;
    }

    case IDX_REGENERATE: {
      char tmp[7];
      SharedReadingClient::regeneratePairCode(tmp);
      SETTINGS.saveToFile();
      requestUpdate();
      break;
    }

    case IDX_CLEAR_PEER:
      SharedReadingClient::clearPeerCache();
      SETTINGS.saveToFile();
      requestUpdate();
      break;
  }
}

void SharedReadingSettingsActivity::render(RenderLock&&) {
  renderer.clearScreen();

  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.headerHeight}, tr(STR_SHARED_READING));

  const int contentTop = metrics.topPadding + metrics.headerHeight + metrics.verticalSpacing;
  // Reserve a couple of lines at the bottom for the privacy disclosure.
  constexpr int privacyLineHeight = 18;
  const int contentHeight =
      pageHeight - contentTop - metrics.buttonHintsHeight - metrics.verticalSpacing * 2 - privacyLineHeight;

  GUI.drawList(
      renderer, Rect{0, contentTop, pageWidth, contentHeight}, MENU_ITEMS, static_cast<int>(selectedIndex),
      [](int index) { return std::string(I18N.get(menuNames[index])); }, nullptr, nullptr,
      [](int index) -> std::string {
        switch (index) {
          case IDX_ENABLED:
            return std::string(SETTINGS.sharedReadingEnabled ? tr(STR_STATE_ON) : tr(STR_STATE_OFF));
          case IDX_PAIR_CODE:
            return SETTINGS.sharedReadingPairCode[0] ? std::string(SETTINGS.sharedReadingPairCode)
                                                     : std::string(tr(STR_NOT_SET));
          case IDX_REGENERATE:
          case IDX_CLEAR_PEER:
          default:
            return "";
        }
      },
      true);

  // Privacy disclosure at the bottom of the content area, just above the
  // button hints. Small font so it doesn't dominate.
  const int privacyY = pageHeight - metrics.buttonHintsHeight - metrics.verticalSpacing - privacyLineHeight + 4;
  renderer.drawText(SMALL_FONT_ID, metrics.contentSidePadding, privacyY, tr(STR_SHARED_READING_PRIVACY));

  const auto labels = mappedInput.mapLabels(tr(STR_BACK), tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();
}
