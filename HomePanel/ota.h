#pragma once
// Firmware (and asset blob) updates through LANcap (WALLPAD_PROXY.md 7.8): LANcap keeps a signed package and hands out the
// pieces the panel asks for over the video link; the panel checks an ECDSA P-256 signature (public key in ota_key.h, the
// private key stays on the PC), writes the app to the other OTA slot and keeps a changed asset blob in PSRAM, and applies
// both at an idle moment with a restart. A new app that does not run 60 s is rolled back by the bootloader.
#include <stdint.h>
#include <stddef.h>

uint64_t otaOwnBuild();                    // this firmware's build (YYYYMMDDhhmmss of its compile)
void otaBootCheck();                       // setup(): the result of the last update (NVS), before anything else
void otaTick();                            // loop(): marks a new app good after it ran 60 s
void otaAnnounce(const char* rest);        // the LANcap line after "OTA|": "S|<target>|<build>|<size>"
void otaLinkDown();                        // LANcap's event link is gone: its announcement no longer holds

// Video task (it owns the link).
bool otaWantsLink();                       // a download is going on (connect for it)
void otaPump(bool busy, bool (*up)(const char*));   // ask for the next pieces (not while busy: call, playback, CCTV)
bool otaRecord(char type, const uint8_t* rec, size_t n);   // a K or Y record (rec[0] is the type); true if taken
void otaLinkLost();                        // the video link ended: pieces asked for are not coming
void otaStep();                            // apply once the UI parked (restarts the panel)

// UI loop.
bool otaReady();                           // downloaded and checked, waiting for an idle moment
void otaRequestApply();                    // now: the UI parks, the video task writes and restarts
bool otaApplying();                        // the UI must stop drawing and touching assets
void otaUiParked();
void otaCheckNow();                        // serial: forget a backoff, look at the announcement again
void otaDrop();                            // serial test: forget a fetched update (not applied) and fetch it again
void otaStatus(char* out, size_t n);

// The settings row and the notice after an update (same wording as the tab app; user 2026-12-12).
const char* otaVersion();                  // the shared VERSION this firmware was built with (e.g. "1.0.0")
struct OtaView {
  uint64_t own, offer;                     // builds (YYYYMMDDhhmmss); offer 0 = LANcap holds none
  char offerName[16];                      // the offered version (LANcap's name field)
  bool seen;                               // LANcap sent an OTA line on this link (else: cannot check)
  bool waiting;                            // an offer to fetch that has not started yet
  bool rolledBack;                         // the offer is the build that was rolled back
  uint8_t phase;                           // 0 idle, 1 header, 2 app, 3 assets, 4 ready, 5 apply, 6 failed
  uint8_t percent;
  char why[20];
  uint32_t installedAt;                    // epoch of the last update applied here (0: none known)
};
void otaView(OtaView& v);
bool otaJustApplied();                     // this start is the first after an update (once)
void otaBuildText(uint64_t build, char* out, size_t n);   // "2026.12.12 22:30"
