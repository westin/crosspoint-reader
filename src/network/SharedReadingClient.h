#pragma once
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <cstdint>
#include <string>

#include "PeerStatus.h"

// Build-time relay endpoint. Override with -DCROSSPOINT_SHARED_READING_RELAY_URL="..." in
// platformio.ini or platformio.local.ini. The client also honors a runtime
// override read once at startup from /.crosspoint/relay_override.txt.
#ifndef CROSSPOINT_SHARED_READING_RELAY_URL
#define CROSSPOINT_SHARED_READING_RELAY_URL "https://crosspoint-relay.example.com/v1/share"
#endif

// SharedReadingClient
//
// Single-pair, opt-in mirroring of the OTHER device's last-read book + progress.
// All HTTPS calls go through HttpDownloader (NetworkClientSecure setInsecure).
//
// Threading: the file IO around peer_status.bin and the in-memory cache are
// guarded by a single static mutex. Safe to call from the home pull task,
// the reader push hooks, and the sleep-entry path on the main thread.
//
// The client never brings WiFi up on its own EXCEPT when pushOnSleep() is
// called; pullPeerStatus() and the heartbeat path require an existing
// connection.
namespace SharedReadingClient {

// Initialize internal state (mutex, runtime relay-URL override, cached deviceId).
// Idempotent. Call once during boot before any other entry point.
void begin();

// Generate and persist a fresh 6-char pair code from the unambiguous alphabet
// [A-HJ-NP-Z2-9]. Writes to SETTINGS, callers should saveToFile() afterwards.
// Also clears any cached peer status (new code = new peer relationship).
void regeneratePairCode(char outCode[7]);

// Drop the cached peer status and any "trusted" peerDeviceId. Call this when
// the user changes the pair code or hits "Clear Peer Status".
void clearPeerCache();

// Try to load the most recent cached PeerStatus from disk into `out`.
// Returns false if the file doesn't exist, is corrupt, or was written under
// a different pair code than the one currently configured.
bool loadCachedPeerStatus(PeerStatus& out);

// Push this device's current book to the relay.
// Caller must ensure WiFi is associated unless `bringUpWifi` is true.
// `bringUpWifi=true` uses WIFI_STORE.getLastConnectedSsid() for a one-shot
// connect (sleep-entry path). Bounded to roughly `timeoutMs` total.
//
// Pass `bookPath` so the client can debounce identical pushes; pass empty
// title/author to clear the peer-side display (no current book).
//
// Returns true on a successful HTTP exchange.
bool pushLocalStatus(const std::string& bookPath, const std::string& title, const std::string& author,
                     uint8_t progressPct, bool bringUpWifi, uint32_t timeoutMs);

// Cheap, in-memory note of the user's current reading state. The reader
// activities call this on every saveProgress so the sleep-entry path can
// replay the same payload without re-opening the book. No I/O, no network.
void rememberReadingState(const std::string& bookPath, const std::string& title, const std::string& author,
                          uint8_t progressPct);

// Returns true if rememberReadingState() has been called this boot.
bool hasRememberedReadingState();

// Reader heartbeat: call from saveProgress. Pushes only if (a) feature is
// configured, (b) WiFi is already up (no auto-connect), and (c) it has been
// at least `minIntervalMs` since the last successful push. Cheap to call
// repeatedly; the gate is internal.
void heartbeatPushIfDue(const std::string& bookPath, const std::string& title, const std::string& author,
                        uint8_t progressPct, uint32_t minIntervalMs);

// Convenience for the sleep-entry path: attempts to bring up WiFi using the
// last-known SSID and push the most recently remembered reading state.
// Hard-bounded at ~10 s. Returns true on success. The CALLER is responsible
// for showing/clearing any "Sharing reading progress..." popup around this call.
bool pushOnSleep();

// Fetch the peer's status from the relay. Requires an existing WiFi connection.
// On success the peer-side fields of `out` are populated and the cache file
// is updated. Returns false on network error, no peer record yet, or if the
// only entries come from a different deviceId than the trusted peer.
bool pullPeerStatus(PeerStatus& out);

// Tear down anything that holds an HTTPS / mbedtls handle, called by
// OtaUpdater before it begins so the two don't collide.
void shutdown();

// True if the user enabled the feature AND set a non-empty pair code.
bool isConfigured();

}  // namespace SharedReadingClient
