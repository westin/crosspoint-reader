#include "SharedReadingClient.h"

#include <Arduino.h>
#include <HTTPClient.h>
#include <HalStorage.h>
#include <Logging.h>
#include <NetworkClient.h>
#include <NetworkClientSecure.h>
#include <WiFi.h>
#include <esp_random.h>
#include <time.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>

#include "CrossPointSettings.h"
#include "WifiCredentialStore.h"

namespace {

// File paths
constexpr char PEER_CACHE_PATH[] = "/.crosspoint/peer_status.bin";
constexpr char RELAY_OVERRIDE_PATH[] = "/.crosspoint/relay_override.txt";
constexpr char CROSSPOINT_DIR[] = "/.crosspoint";

// Pair-code alphabet: 32 chars, no ambiguous 0/O/1/I.
constexpr char PAIR_ALPHABET[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
constexpr size_t PAIR_ALPHABET_LEN = sizeof(PAIR_ALPHABET) - 1;

// Hard cap on relay response body bytes (line-based key=value).
constexpr size_t MAX_RESPONSE_BYTES = 4096;

// Wifi-bring-up retry granularity for sleep push.
constexpr uint32_t WIFI_POLL_INTERVAL_MS = 200;

SemaphoreHandle_t g_mutex = nullptr;
std::string g_relayUrl;
bool g_initialized = false;
// Track the last book/progress we successfully pushed so we can debounce.
std::string g_lastPushedBookPath;
uint8_t g_lastPushedProgress = 0xFF;
uint32_t g_lastPushedAtMs = 0;

// In-memory note of the user's current reading state. Updated cheaply by the
// reader activities on every page turn so the sleep-entry path can replay it.
std::string g_rememberedBookPath;
std::string g_rememberedTitle;
std::string g_rememberedAuthor;
uint8_t g_rememberedProgress = 0;
bool g_haveRemembered = false;

struct Lock {
  Lock() {
    if (g_mutex) xSemaphoreTake(g_mutex, portMAX_DELAY);
  }
  ~Lock() {
    if (g_mutex) xSemaphoreGive(g_mutex);
  }
  Lock(const Lock&) = delete;
  Lock& operator=(const Lock&) = delete;
};

void deriveDeviceIdIfMissing() {
  if (SETTINGS.sharedReadingDeviceId[0] != '\0') return;

  // 32 bits of esp_random() -> 8 hex chars. Generated once on first boot and
  // persisted in settings, so it's stable across reboots without depending on
  // the WiFi radio being initialized. Avoids leaking MAC fragments to the relay.
  const uint32_t id = esp_random();
  snprintf(SETTINGS.sharedReadingDeviceId, sizeof(SETTINGS.sharedReadingDeviceId), "%08X", static_cast<unsigned>(id));
  LOG_INF("SHRD", "Derived deviceId %s", SETTINGS.sharedReadingDeviceId);
  SETTINGS.saveToFile();
}

void loadRelayUrl() {
  g_relayUrl = CROSSPOINT_SHARED_READING_RELAY_URL;
  if (!Storage.exists(RELAY_OVERRIDE_PATH)) return;
  String contents = Storage.readFile(RELAY_OVERRIDE_PATH);
  contents.trim();
  if (contents.length() == 0) return;
  g_relayUrl = contents.c_str();
  LOG_INF("SHRD", "Relay URL override active");
}

bool ensureWifi(uint32_t timeoutMs) {
  if (WiFi.status() == WL_CONNECTED) return true;
  if (timeoutMs == 0) return false;

  const std::string& ssid = WIFI_STORE.getLastConnectedSsid();
  if (ssid.empty()) {
    LOG_DBG("SHRD", "No last-connected SSID; skipping connect");
    return false;
  }
  const WifiCredential* cred = WIFI_STORE.findCredential(ssid);
  if (!cred) {
    LOG_DBG("SHRD", "No saved credential for last SSID; skipping connect");
    return false;
  }

  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.begin(cred->ssid.c_str(), cred->password.c_str());
  const uint32_t start = millis();
  while (WiFi.status() != WL_CONNECTED) {
    if (millis() - start >= timeoutMs) {
      LOG_DBG("SHRD", "WiFi connect timed out after %ums", static_cast<unsigned>(millis() - start));
      WiFi.disconnect(true, true);
      return false;
    }
    delay(WIFI_POLL_INTERVAL_MS);
  }
  return true;
}

bool isHttps(const std::string& url) { return url.size() > 8 && url.compare(0, 8, "https://") == 0; }

// Build a NetworkClient appropriate for the relay URL.
std::unique_ptr<NetworkClient> makeClient() {
  if (isHttps(g_relayUrl)) {
    auto* sc = new NetworkClientSecure();
    sc->setInsecure();
    return std::unique_ptr<NetworkClient>(sc);
  }
  return std::unique_ptr<NetworkClient>(new NetworkClient());
}

void appendLine(std::string& body, const char* key, const std::string& value) {
  body += key;
  body += '=';
  // Strip newlines to keep the line-based format unambiguous.
  for (char c : value) {
    if (c == '\n' || c == '\r') continue;
    body += c;
  }
  body += '\n';
}

// Caller must hold the mutex.
bool writeCacheFile(const PeerStatus& status) {
  Storage.mkdir(CROSSPOINT_DIR);
  FsFile f;
  if (!Storage.openFileForWrite("SHRD", PEER_CACHE_PATH, f)) {
    LOG_ERR("SHRD", "Could not open peer_status.bin for write");
    return false;
  }
  const bool ok = status.serialize(f);
  f.close();
  return ok;
}

// Parse a key=value line stream from the relay GET into a PeerStatus.
// Expected keys: deviceId, epoch, progressPct, title, author, server_now (optional).
// Returns true on success and a populated *out*; populates *outServerNow* when present.
bool parseResponse(const std::string& body, PeerStatus& out, uint64_t* outServerNow) {
  std::string deviceId, title, author;
  uint64_t epoch = 0;
  uint64_t serverNow = 0;
  uint32_t progressPct32 = 0;
  bool sawAny = false;

  size_t pos = 0;
  while (pos < body.size()) {
    const size_t eol = body.find('\n', pos);
    const size_t lineEnd = (eol == std::string::npos) ? body.size() : eol;
    const std::string line = body.substr(pos, lineEnd - pos);
    pos = lineEnd + 1;

    const size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    const std::string k = line.substr(0, eq);
    std::string v = line.substr(eq + 1);
    // Strip trailing CR (server may send CRLF).
    while (!v.empty() && (v.back() == '\r' || v.back() == ' ')) v.pop_back();

    if (k == "deviceId" && v.size() <= PeerStatus::MAX_DEVICE_ID_BYTES) {
      deviceId = v;
      sawAny = true;
    } else if (k == "epoch") {
      epoch = strtoull(v.c_str(), nullptr, 10);
      sawAny = true;
    } else if (k == "progressPct") {
      progressPct32 = static_cast<uint32_t>(strtoul(v.c_str(), nullptr, 10));
      sawAny = true;
    } else if (k == "title") {
      if (v.size() > PeerStatus::MAX_TITLE_BYTES) v.resize(PeerStatus::MAX_TITLE_BYTES);
      title = v;
      sawAny = true;
    } else if (k == "author") {
      if (v.size() > PeerStatus::MAX_AUTHOR_BYTES) v.resize(PeerStatus::MAX_AUTHOR_BYTES);
      author = v;
      sawAny = true;
    } else if (k == "server_now") {
      serverNow = strtoull(v.c_str(), nullptr, 10);
    }
  }

  if (!sawAny || deviceId.empty() || title.empty() || epoch == 0) return false;

  out.peerDeviceId = std::move(deviceId);
  out.epoch = epoch;
  out.progressPct = progressPct32 > 100 ? 100 : static_cast<uint8_t>(progressPct32);
  out.title = std::move(title);
  out.author = std::move(author);
  if (outServerNow) *outServerNow = serverNow;
  return true;
}

}  // namespace

namespace SharedReadingClient {

void begin() {
  if (g_initialized) return;
  g_mutex = xSemaphoreCreateMutex();
  if (!g_mutex) {
    LOG_ERR("SHRD", "Failed to create mutex");
    return;
  }
  loadRelayUrl();
  deriveDeviceIdIfMissing();
  g_initialized = true;
}

bool isConfigured() {
  return g_initialized && SETTINGS.sharedReadingEnabled && SETTINGS.sharedReadingPairCode[0] != '\0';
}

void regeneratePairCode(char outCode[7]) {
  Lock lock;
  for (int i = 0; i < 6; ++i) {
    SETTINGS.sharedReadingPairCode[i] = PAIR_ALPHABET[esp_random() % PAIR_ALPHABET_LEN];
  }
  SETTINGS.sharedReadingPairCode[6] = '\0';
  // New code = new peer relationship.
  SETTINGS.sharedReadingPeerDeviceId[0] = '\0';
  if (Storage.exists(PEER_CACHE_PATH)) Storage.remove(PEER_CACHE_PATH);
  if (outCode) memcpy(outCode, SETTINGS.sharedReadingPairCode, 7);
  g_lastPushedBookPath.clear();
  g_lastPushedProgress = 0xFF;
  g_lastPushedAtMs = 0;
  LOG_INF("SHRD", "Regenerated pair code");
}

void clearPeerCache() {
  Lock lock;
  SETTINGS.sharedReadingPeerDeviceId[0] = '\0';
  if (Storage.exists(PEER_CACHE_PATH)) Storage.remove(PEER_CACHE_PATH);
}

bool loadCachedPeerStatus(PeerStatus& out) {
  Lock lock;
  out = {};
  if (!Storage.exists(PEER_CACHE_PATH)) return false;
  FsFile f;
  if (!Storage.openFileForRead("SHRD", PEER_CACHE_PATH, f)) return false;
  const bool ok = out.deserialize(f);
  f.close();
  if (!ok) return false;
  // Reject if the cache was written under a different pair code.
  if (out.pairCode != SETTINGS.sharedReadingPairCode) {
    LOG_DBG("SHRD", "Cached peer status under stale pair code, ignoring");
    out = {};
    return false;
  }
  return true;
}

bool pushLocalStatus(const std::string& bookPath, const std::string& title, const std::string& author,
                     uint8_t progressPct, bool bringUpWifi, uint32_t timeoutMs) {
  if (!isConfigured()) return false;

  // Debounce identical payloads pushed within 60 s. Ignored if bookPath is empty
  // (clearing the peer display always pushes through).
  if (!bookPath.empty() && bookPath == g_lastPushedBookPath && progressPct == g_lastPushedProgress &&
      g_lastPushedAtMs != 0 && (millis() - g_lastPushedAtMs) < 60000UL) {
    return true;
  }

  const uint32_t startMs = millis();
  const uint32_t connectBudget = bringUpWifi ? std::min<uint32_t>(timeoutMs, 10000U) : 0U;
  if (!ensureWifi(connectBudget)) return false;
  if (millis() - startMs >= timeoutMs) return false;

  Lock lock;

  std::unique_ptr<NetworkClient> client = makeClient();
  HTTPClient http;
  http.setTimeout(timeoutMs);
  http.begin(*client, g_relayUrl.c_str());
  http.addHeader("User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION);
  http.addHeader("Content-Type", "text/plain; charset=utf-8");
  http.addHeader("X-CP-Pair", SETTINGS.sharedReadingPairCode);
  http.addHeader("X-CP-Device", SETTINGS.sharedReadingDeviceId);

  // Truncate title/author defensively at the protocol boundary.
  std::string safeTitle = title;
  if (safeTitle.size() > PeerStatus::MAX_TITLE_BYTES) safeTitle.resize(PeerStatus::MAX_TITLE_BYTES);
  std::string safeAuthor = author;
  if (safeAuthor.size() > PeerStatus::MAX_AUTHOR_BYTES) safeAuthor.resize(PeerStatus::MAX_AUTHOR_BYTES);

  std::string body;
  body.reserve(256);
  appendLine(body, "deviceId", SETTINGS.sharedReadingDeviceId);
  appendLine(body, "epoch", std::to_string(static_cast<uint64_t>(time(nullptr))));
  appendLine(body, "progressPct", std::to_string(progressPct > 100 ? 100 : progressPct));
  appendLine(body, "title", safeTitle);
  appendLine(body, "author", safeAuthor);

  const int code = http.POST(reinterpret_cast<uint8_t*>(&body[0]), body.size());
  http.end();

  if (code < 200 || code >= 300) {
    LOG_ERR("SHRD", "Push failed: HTTP %d", code);
    return false;
  }

  g_lastPushedBookPath = bookPath;
  g_lastPushedProgress = progressPct;
  g_lastPushedAtMs = millis();
  LOG_INF("SHRD", "Push ok (%zu bytes, %ums)", body.size(), static_cast<unsigned>(millis() - startMs));
  return true;
}

void rememberReadingState(const std::string& bookPath, const std::string& title, const std::string& author,
                          uint8_t progressPct) {
  Lock lock;
  g_rememberedBookPath = bookPath;
  g_rememberedTitle = title;
  g_rememberedAuthor = author;
  g_rememberedProgress = progressPct;
  g_haveRemembered = true;
}

bool hasRememberedReadingState() { return g_haveRemembered; }

void heartbeatPushIfDue(const std::string& bookPath, const std::string& title, const std::string& author,
                        uint8_t progressPct, uint32_t minIntervalMs) {
  if (!isConfigured()) return;
  // Don't bring up WiFi for opportunistic heartbeats - too costly per CLAUDE.md.
  if (WiFi.status() != WL_CONNECTED) return;
  if (g_lastPushedAtMs != 0 && (millis() - g_lastPushedAtMs) < minIntervalMs) return;
  pushLocalStatus(bookPath, title, author, progressPct, /*bringUpWifi=*/false, /*timeoutMs=*/8000);
}

bool pushOnSleep() {
  if (!isConfigured()) return false;
  if (!g_haveRemembered) {
    LOG_DBG("SHRD", "Skipping sleep push: no remembered reading state");
    return false;
  }
  if (WIFI_STORE.getLastConnectedSsid().empty()) {
    LOG_DBG("SHRD", "Skipping sleep push: no last WiFi");
    return false;
  }
  // Snapshot under lock so the values can't shift mid-call.
  std::string bookPath, title, author;
  uint8_t progressPct;
  {
    Lock lock;
    bookPath = g_rememberedBookPath;
    title = g_rememberedTitle;
    author = g_rememberedAuthor;
    progressPct = g_rememberedProgress;
  }
  // Skip if we successfully pushed this exact state in the last 60 s
  // (same path + progress) - the heartbeat already covered it.
  if (!bookPath.empty() && bookPath == g_lastPushedBookPath && progressPct == g_lastPushedProgress &&
      g_lastPushedAtMs != 0 && (millis() - g_lastPushedAtMs) < 60000UL) {
    return false;
  }
  return pushLocalStatus(bookPath, title, author, progressPct, /*bringUpWifi=*/true, /*timeoutMs=*/10000);
}

bool pullPeerStatus(PeerStatus& out) {
  if (!isConfigured()) return false;
  if (WiFi.status() != WL_CONNECTED) return false;

  Lock lock;
  std::unique_ptr<NetworkClient> client = makeClient();
  HTTPClient http;
  http.setTimeout(10000);
  http.begin(*client, g_relayUrl.c_str());
  http.addHeader("User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION);
  http.addHeader("X-CP-Pair", SETTINGS.sharedReadingPairCode);
  http.addHeader("X-CP-Device", SETTINGS.sharedReadingDeviceId);

  const int code = http.GET();
  if (code != HTTP_CODE_OK) {
    LOG_ERR("SHRD", "Pull failed: HTTP %d", code);
    http.end();
    return false;
  }

  const int reportedSize = http.getSize();
  if (reportedSize > 0 && static_cast<size_t>(reportedSize) > MAX_RESPONSE_BYTES) {
    LOG_ERR("SHRD", "Pull payload too big: %d", reportedSize);
    http.end();
    return false;
  }

  String body = http.getString();
  http.end();
  if (body.length() == 0) return false;
  if (body.length() > MAX_RESPONSE_BYTES) body.remove(MAX_RESPONSE_BYTES);

  PeerStatus parsed;
  uint64_t serverNow = 0;
  if (!parseResponse(std::string(body.c_str()), parsed, &serverNow)) {
    LOG_DBG("SHRD", "Pull: no peer record yet");
    return false;
  }

  // Trust-on-first-use: ignore entries from any deviceId other than the
  // first one we ever saw (until the user clears the cache).
  if (SETTINGS.sharedReadingPeerDeviceId[0] == '\0') {
    strncpy(SETTINGS.sharedReadingPeerDeviceId, parsed.peerDeviceId.c_str(),
            sizeof(SETTINGS.sharedReadingPeerDeviceId) - 1);
    SETTINGS.sharedReadingPeerDeviceId[sizeof(SETTINGS.sharedReadingPeerDeviceId) - 1] = '\0';
    LOG_INF("SHRD", "Trusted peer deviceId %s", SETTINGS.sharedReadingPeerDeviceId);
    SETTINGS.saveToFile();
  } else if (parsed.peerDeviceId != SETTINGS.sharedReadingPeerDeviceId) {
    LOG_DBG("SHRD", "Ignoring entry from untrusted peer %s", parsed.peerDeviceId.c_str());
    return false;
  }

  parsed.pairCode = SETTINGS.sharedReadingPairCode;
  // If the local clock isn't NTP-synced (epoch < ~2020), pin to the relay's
  // server_now so the "Nm ago" label still makes sense on the home screen.
  if (serverNow != 0 && time(nullptr) < 1577836800ULL /* 2020-01-01 */) {
    // We don't try to fix the system clock here - it is set by the OTA / web
    // server flows when WiFi is up. Just stash the relay-relative epoch.
    parsed.epoch = serverNow;
  }

  if (writeCacheFile(parsed)) {
    out = std::move(parsed);
    return true;
  }
  return false;
}

void shutdown() {
  // Nothing persistent to tear down today (HTTPClient instances are scoped
  // to each call). We still drop our cached push-debounce so subsequent
  // calls re-establish state. OTA owns the radio after this point.
  Lock lock;
  g_lastPushedBookPath.clear();
  g_lastPushedProgress = 0xFF;
  g_lastPushedAtMs = 0;
}

}  // namespace SharedReadingClient
