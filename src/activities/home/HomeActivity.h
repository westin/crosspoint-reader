#pragma once
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <functional>
#include <vector>

#include "../Activity.h"
#include "./FileBrowserActivity.h"
#include "PeerStatus.h"
#include "util/ButtonNavigator.h"

struct RecentBook;
struct Rect;

class HomeActivity final : public Activity {
  ButtonNavigator buttonNavigator;
  int selectorIndex = 0;
  bool recentsLoading = false;
  bool recentsLoaded = false;
  bool firstRenderDone = false;
  bool hasOpdsServers = false;
  bool coverRendered = false;      // Track if cover has been rendered once
  bool coverBufferStored = false;  // Track if cover buffer is stored
  uint8_t* coverBuffer = nullptr;  // HomeActivity's own buffer for cover image
  std::vector<RecentBook> recentBooks;

  // ---- Shared Reading peer status ----
  // Background task fetches the peer's status periodically when WiFi is up.
  // The task NEVER touches renderer / activity state directly: it writes the
  // result to `stagedPeer` under `stageMutex` and sets `peerStatusDirty`.
  // loop() consumes the flag on the activity thread and triggers a redraw.
  PeerStatus currentPeer;                             // owned by activity thread, used by render()
  PeerStatus stagedPeer;                              // written by pull task under stageMutex
  uint64_t currentServerNow = 0;                      // reference time for "ago" formatting
  uint64_t stagedServerNow = 0;                       // ditto, written by pull task
  SemaphoreHandle_t stageMutex = nullptr;             // guards stagedPeer / stagedServerNow
  EventGroupHandle_t pullStop = nullptr;              // bit0 = stop request, bit1 = task exited
  TaskHandle_t pullTask = nullptr;                    // 8 KB stack, deleted in onExit()
  volatile bool peerStatusDirty = false;              // set by task, cleared by loop()
  volatile bool pullInFlight = false;                 // for the strip's "syncing" indicator
  bool peerStatusFeatureEnabled = false;              // cached SETTINGS state at onEnter
  static void pullTaskTrampoline(void* param);
  void pullTaskBody();
  // ----

  void onSelectBook(const std::string& path);
  void onFileBrowserOpen();
  void onRecentsOpen();
  void onSettingsOpen();
  void onFileTransferOpen();
  void onOpdsBrowserOpen();

  int getMenuItemCount() const;
  bool storeCoverBuffer();    // Store frame buffer for cover image
  bool restoreCoverBuffer();  // Restore frame buffer from stored cover
  void freeCoverBuffer();     // Free the stored cover buffer
  void loadRecentBooks(int maxBooks);
  void loadRecentCovers(int coverHeight);

 public:
  explicit HomeActivity(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : Activity("Home", renderer, mappedInput) {}
  void onEnter() override;
  void onExit() override;
  void loop() override;
  void render(RenderLock&&) override;
};
