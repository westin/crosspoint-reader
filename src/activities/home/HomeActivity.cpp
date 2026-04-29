#include "HomeActivity.h"

#include <Arduino.h>
#include <Bitmap.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Utf8.h>
#include <WiFi.h>
#include <Xtc.h>
#include <time.h>

#include <cstring>
#include <vector>

#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "MappedInputManager.h"
#include "OpdsServerStore.h"
#include "PeerStatus.h"
#include "RecentBooksStore.h"
#include "components/UITheme.h"
#include "fontIds.h"
#include "network/SharedReadingClient.h"

namespace {
// Pull cadence: try every 5 minutes when home is the active activity.
// The task self-exits within ~1 s of being signalled to stop.
// pdMS_TO_TICKS is a macro that may not be a constant expression on every
// FreeRTOS port, so use const (file-scope, internal linkage).
const TickType_t PULL_INTERVAL_TICKS = pdMS_TO_TICKS(5 * 60 * 1000);
const TickType_t PULL_TICK_GRANULARITY = pdMS_TO_TICKS(1000);
constexpr UBaseType_t PULL_TASK_STACK_BYTES = 8192;
constexpr EventBits_t PULL_STOP_REQUEST = 1 << 0;
constexpr EventBits_t PULL_EXITED = 1 << 1;
}  // namespace

int HomeActivity::getMenuItemCount() const {
  int count = 4;  // File Browser, Recents, File transfer, Settings
  if (!recentBooks.empty()) {
    count += recentBooks.size();
  }
  if (hasOpdsServers) {
    count++;
  }
  return count;
}

void HomeActivity::loadRecentBooks(int maxBooks) {
  recentBooks.clear();
  const auto& books = RECENT_BOOKS.getBooks();
  recentBooks.reserve(std::min(static_cast<int>(books.size()), maxBooks));

  for (const RecentBook& book : books) {
    // Limit to maximum number of recent books
    if (recentBooks.size() >= maxBooks) {
      break;
    }

    // Skip if file no longer exists
    if (!Storage.exists(book.path.c_str())) {
      continue;
    }

    recentBooks.push_back(book);
  }
}

void HomeActivity::loadRecentCovers(int coverHeight) {
  recentsLoading = true;
  bool showingLoading = false;
  Rect popupRect;

  int progress = 0;
  for (RecentBook& book : recentBooks) {
    if (!book.coverBmpPath.empty()) {
      std::string coverPath = UITheme::getCoverThumbPath(book.coverBmpPath, coverHeight);
      if (!Storage.exists(coverPath.c_str())) {
        // If epub, try to load the metadata for title/author and cover
        if (FsHelpers::hasEpubExtension(book.path)) {
          Epub epub(book.path, "/.crosspoint");
          // Skip loading css since we only need metadata here
          epub.load(false, true);

          // Try to generate thumbnail image for Continue Reading card
          if (!showingLoading) {
            showingLoading = true;
            popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
          }
          GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
          bool success = epub.generateThumbBmp(coverHeight);
          if (!success) {
            RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
            book.coverBmpPath = "";
          }
          coverRendered = false;
          requestUpdate();
        } else if (FsHelpers::hasXtcExtension(book.path)) {
          // Handle XTC file
          Xtc xtc(book.path, "/.crosspoint");
          if (xtc.load()) {
            // Try to generate thumbnail image for Continue Reading card
            if (!showingLoading) {
              showingLoading = true;
              popupRect = GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
            }
            GUI.fillPopupProgress(renderer, popupRect, 10 + progress * (90 / recentBooks.size()));
            bool success = xtc.generateThumbBmp(coverHeight);
            if (!success) {
              RECENT_BOOKS.updateBook(book.path, book.title, book.author, "");
              book.coverBmpPath = "";
            }
            coverRendered = false;
            requestUpdate();
          }
        }
      }
    }
    progress++;
  }

  recentsLoaded = true;
  recentsLoading = false;
}

void HomeActivity::onEnter() {
  Activity::onEnter();

  hasOpdsServers = OPDS_STORE.hasServers();

  selectorIndex = 0;

  const auto& metrics = UITheme::getInstance().getMetrics();
  loadRecentBooks(metrics.homeRecentBooksCount);

  // Snapshot enabled state for the lifetime of this activity. Toggling the
  // setting requires returning to home anyway (via Settings -> back -> home).
  peerStatusFeatureEnabled = SETTINGS.sharedReadingEnabled != 0;

  if (peerStatusFeatureEnabled) {
    // Seed the strip from disk so it renders immediately, before any pull.
    SharedReadingClient::loadCachedPeerStatus(currentPeer);
    currentServerNow = currentPeer.epoch;  // best-effort reference time

    if (!stageMutex) stageMutex = xSemaphoreCreateMutex();
    if (!pullStop) pullStop = xEventGroupCreate();
    if (stageMutex && pullStop && !pullTask) {
      xEventGroupClearBits(pullStop, PULL_STOP_REQUEST | PULL_EXITED);
      peerStatusDirty = false;
      pullInFlight = false;
      const BaseType_t ok = xTaskCreate(&HomeActivity::pullTaskTrampoline, "SHRD-pull", PULL_TASK_STACK_BYTES, this, 1,
                                        &pullTask);
      if (ok != pdPASS) {
        LOG_ERR("SHRD", "Failed to create pull task");
        pullTask = nullptr;
      }
    }
  }

  // Trigger first update
  requestUpdate();
}

void HomeActivity::onExit() {
  Activity::onExit();

  // Free the stored cover buffer if any
  freeCoverBuffer();

  // Stop the pull task before tearing down. We never vTaskDelete() it directly
  // - that could leak sockets if mid-mbedtls handshake. Instead we signal the
  // stop bit, then wait up to 20 s for the task to self-exit.
  if (pullTask && pullStop) {
    xEventGroupSetBits(pullStop, PULL_STOP_REQUEST);
    const EventBits_t bits = xEventGroupWaitBits(pullStop, PULL_EXITED, pdFALSE, pdTRUE, pdMS_TO_TICKS(20000));
    if (!(bits & PULL_EXITED)) {
      LOG_ERR("SHRD", "Pull task did not exit cleanly within 20 s; forcing delete");
      vTaskDelete(pullTask);
    }
    pullTask = nullptr;
  }
  if (pullStop) {
    vEventGroupDelete(pullStop);
    pullStop = nullptr;
  }
  if (stageMutex) {
    vSemaphoreDelete(stageMutex);
    stageMutex = nullptr;
  }
}

void HomeActivity::pullTaskTrampoline(void* param) { static_cast<HomeActivity*>(param)->pullTaskBody(); }

void HomeActivity::pullTaskBody() {
  // Run an immediate pull on entry so the strip refreshes as soon as home
  // appears (e.g. after wake from sleep), then poll every PULL_INTERVAL_TICKS.
  TickType_t nextPullTick = xTaskGetTickCount();
  uint32_t consecutiveFailures = 0;

  while (true) {
    // Check stop bit first - non-blocking peek.
    EventBits_t bits = xEventGroupGetBits(pullStop);
    if (bits & PULL_STOP_REQUEST) break;

    // Sleep until either a pull is due or stop is requested. We tick at
    // PULL_TICK_GRANULARITY so we never sit longer than ~1 s past a stop.
    while (xTaskGetTickCount() < nextPullTick) {
      bits = xEventGroupWaitBits(pullStop, PULL_STOP_REQUEST, pdFALSE, pdFALSE, PULL_TICK_GRANULARITY);
      if (bits & PULL_STOP_REQUEST) {
        xEventGroupSetBits(pullStop, PULL_EXITED);
        vTaskDelete(nullptr);
        return;
      }
    }

    // Skip if WiFi isn't already up; pull never auto-connects (battery cost).
    if (WiFi.status() != WL_CONNECTED) {
      // Backoff a bit so we don't busy-loop checking - same cadence as success.
      nextPullTick += PULL_INTERVAL_TICKS;
      continue;
    }

    pullInFlight = true;
    PeerStatus fetched;
    const bool ok = SharedReadingClient::pullPeerStatus(fetched);
    pullInFlight = false;

    if (ok) {
      consecutiveFailures = 0;
      // Stage the result; loop() will pick it up on the activity thread.
      if (stageMutex && xSemaphoreTake(stageMutex, pdMS_TO_TICKS(500)) == pdTRUE) {
        stagedPeer = std::move(fetched);
        // We don't have NTP-stable epoch on every device; use stagedPeer.epoch
        // as the reference (server pinned it via parseResponse).
        stagedServerNow = stagedPeer.epoch;
        peerStatusDirty = true;
        xSemaphoreGive(stageMutex);
      }
      nextPullTick = xTaskGetTickCount() + PULL_INTERVAL_TICKS;
    } else {
      consecutiveFailures++;
      // Exponential backoff capped at 30 minutes (5, 10, 20, 30 minutes).
      uint32_t backoffMin = 5;
      for (uint32_t i = 1; i < consecutiveFailures && backoffMin < 30; ++i) backoffMin *= 2;
      if (backoffMin > 30) backoffMin = 30;
      nextPullTick = xTaskGetTickCount() + pdMS_TO_TICKS(backoffMin * 60u * 1000u);
    }
  }

  if (pullStop) xEventGroupSetBits(pullStop, PULL_EXITED);
  vTaskDelete(nullptr);
}

bool HomeActivity::storeCoverBuffer() {
  uint8_t* frameBuffer = renderer.getFrameBuffer();
  if (!frameBuffer) {
    return false;
  }

  // Free any existing buffer first
  freeCoverBuffer();

  const size_t bufferSize = renderer.getBufferSize();
  coverBuffer = static_cast<uint8_t*>(malloc(bufferSize));
  if (!coverBuffer) {
    return false;
  }

  memcpy(coverBuffer, frameBuffer, bufferSize);
  return true;
}

bool HomeActivity::restoreCoverBuffer() {
  if (!coverBuffer) {
    return false;
  }

  uint8_t* frameBuffer = renderer.getFrameBuffer();
  if (!frameBuffer) {
    return false;
  }

  const size_t bufferSize = renderer.getBufferSize();
  memcpy(frameBuffer, coverBuffer, bufferSize);
  return true;
}

void HomeActivity::freeCoverBuffer() {
  if (coverBuffer) {
    free(coverBuffer);
    coverBuffer = nullptr;
  }
  coverBufferStored = false;
}

void HomeActivity::loop() {
  // Consume the pull-task's signal on the activity thread before processing
  // input. This is the only place stagedPeer/currentPeer crosses thread.
  if (peerStatusDirty && stageMutex) {
    if (xSemaphoreTake(stageMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
      const bool changed = !currentPeer.sameContentAs(stagedPeer);
      currentPeer = stagedPeer;
      currentServerNow = stagedServerNow;
      peerStatusDirty = false;
      xSemaphoreGive(stageMutex);
      if (changed) requestUpdate();
    }
  }

  const int menuCount = getMenuItemCount();

  buttonNavigator.onNext([this, menuCount] {
    selectorIndex = ButtonNavigator::nextIndex(selectorIndex, menuCount);
    requestUpdate();
  });

  buttonNavigator.onPrevious([this, menuCount] {
    selectorIndex = ButtonNavigator::previousIndex(selectorIndex, menuCount);
    requestUpdate();
  });

  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    // Calculate dynamic indices based on which options are available
    int idx = 0;
    int menuSelectedIndex = selectorIndex - static_cast<int>(recentBooks.size());
    const int fileBrowserIdx = idx++;
    const int recentsIdx = idx++;
    const int opdsLibraryIdx = hasOpdsServers ? idx++ : -1;
    const int fileTransferIdx = idx++;
    const int settingsIdx = idx;

    if (selectorIndex < recentBooks.size()) {
      onSelectBook(recentBooks[selectorIndex].path);
    } else if (menuSelectedIndex == fileBrowserIdx) {
      onFileBrowserOpen();
    } else if (menuSelectedIndex == recentsIdx) {
      onRecentsOpen();
    } else if (menuSelectedIndex == opdsLibraryIdx) {
      onOpdsBrowserOpen();
    } else if (menuSelectedIndex == fileTransferIdx) {
      onFileTransferOpen();
    } else if (menuSelectedIndex == settingsIdx) {
      onSettingsOpen();
    }
  }
}

void HomeActivity::render(RenderLock&&) {
  const auto& metrics = UITheme::getInstance().getMetrics();
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  bool bufferRestored = coverBufferStored && restoreCoverBuffer();

  GUI.drawHeader(renderer, Rect{0, metrics.topPadding, pageWidth, metrics.homeTopPadding},
                 metrics.homeContinueReadingInMenu && !recentBooks.empty() ? recentBooks[0].title.c_str() : nullptr);

  GUI.drawRecentBookCover(renderer, Rect{0, metrics.homeTopPadding, pageWidth, metrics.homeCoverTileHeight},
                          recentBooks, selectorIndex, coverRendered, coverBufferStored, bufferRestored,
                          std::bind(&HomeActivity::storeCoverBuffer, this));

  // Build menu items dynamically
  std::vector<const char*> menuItems = {tr(STR_BROWSE_FILES), tr(STR_MENU_RECENT_BOOKS), tr(STR_FILE_TRANSFER),
                                        tr(STR_SETTINGS_TITLE)};
  std::vector<UIIcon> menuIcons = {Folder, Recent, Transfer, Settings};

  if (hasOpdsServers) {
    menuItems.insert(menuItems.begin() + 2, tr(STR_OPDS_BROWSER));
    menuIcons.insert(menuIcons.begin() + 2, Library);
  }

  if (metrics.homeContinueReadingInMenu) {
    // Insert Continue Reading at the top if enabled in theme
    menuItems.insert(menuItems.begin(), tr(STR_CONTINUE_READING));
    menuIcons.insert(menuIcons.begin(), Book);
  }

  const int peerStripHeight = peerStatusFeatureEnabled ? BaseTheme::peerStatusStripHeight : 0;
  const int menuTop = metrics.homeTopPadding + metrics.homeCoverTileHeight + metrics.homeMenuTopOffset;
  const int menuHeight = pageHeight - (metrics.headerHeight + metrics.homeTopPadding + metrics.verticalSpacing +
                                       metrics.homeMenuTopOffset + metrics.buttonHintsHeight + peerStripHeight);

  GUI.drawButtonMenu(renderer, Rect{0, menuTop, pageWidth, menuHeight}, static_cast<int>(menuItems.size()),
                     metrics.homeContinueReadingInMenu ? selectorIndex : selectorIndex - recentBooks.size(),
                     [&menuItems](int index) { return std::string(menuItems[index]); },
                     [&menuIcons](int index) { return menuIcons[index]; });

  if (peerStatusFeatureEnabled) {
    const int stripY = pageHeight - metrics.buttonHintsHeight - peerStripHeight;
    GUI.drawPeerStatusStrip(renderer, Rect{0, stripY, pageWidth, peerStripHeight}, currentPeer, currentServerNow,
                            pullInFlight);
  }

  const auto labels = mappedInput.mapLabels("", tr(STR_SELECT), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);

  renderer.displayBuffer();

  if (!firstRenderDone) {
    firstRenderDone = true;
    requestUpdate();
  } else if (!recentsLoaded && !recentsLoading) {
    recentsLoading = true;
    loadRecentCovers(metrics.homeCoverHeight);
  }
}

void HomeActivity::onSelectBook(const std::string& path) { activityManager.goToReader(path); }

void HomeActivity::onFileBrowserOpen() { activityManager.goToFileBrowser(); }

void HomeActivity::onRecentsOpen() { activityManager.goToRecentBooks(); }

void HomeActivity::onSettingsOpen() { activityManager.goToSettings(); }

void HomeActivity::onFileTransferOpen() { activityManager.goToFileTransfer(); }

void HomeActivity::onOpdsBrowserOpen() { activityManager.goToBrowser(); }
