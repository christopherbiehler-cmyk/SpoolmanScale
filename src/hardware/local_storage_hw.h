#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_catalog.h"
#include "services/local_export.h"
#include "services/local_spoolman.h"
#include "services/local_storage.h"

// Device glue of the local inventory storage layer (P2): esp_partition for
// the 64 KB journal region and Arduino SD in "r+" mode for the fixed size
// files. The working structures live in PSRAM and are allocated only when
// the storage is actually set up (test build route now, profile BP_LOCAL
// with P3). The loop calls localStorageTick() once per pass.

// State of activating the local inventory (P3 setup flow).
enum LocalStorageState : uint8_t {
  LS_ACT_IDLE = 0,     // not asked yet
  LS_ACT_DONE,         // loaded and ready
  LS_ACT_NO_CARD,      // LS-01: no microSD card
  LS_ACT_FOUND,        // card carries an inventory, waiting for adopt yes/no
  LS_ACT_ERROR,        // boot/setup failed (see localStorageLastBoot())
};
LocalStorageState localStorageState();
uint32_t localStorageFoundCount();
int localStorageLastBoot();
bool localStorageCardReady();
// Asks the loop to set the inventory up (new card) or load it (own card);
// when the card carries another inventory it stops at LS_ACT_FOUND.
void localStorageRequestActivate();
// Answer to LS_ACT_FOUND: true adopts the card's inventory as this scale's.
void localStorageAdopt(bool yes);
// Forgets the kept inventory id (used when the card is replaced).
void localStorageForgetId();

bool localStorageReady();
// Catalog access for streaming: 0 none, 1 ok, 2 damaged; and the read I/O.
int  localStorageCatalogStatus();
bool localStorageCatalogIo(LsCatalogIo* out);
// Fills the spoolman context (store, base url) for a streaming read.
bool localStorageSpoolmanCtx(LsSpoolmanCtx* out);
// Releases the reader hold taken by localStorageSpoolmanCtx (W1/Review #1).
void localStorageReleaseReader();
bool localStorageAcquireReader(LsStore** store, LsArchiveIndex** archive);
// Archive callbacks exposed for the streaming context.
int localStorageArchiveFindTag(void* ctx, const char* uid);
int localStorageArchiveFindId(void* ctx, uint32_t id);
bool localStorageArchiveReadCb(void* ctx, uint32_t slot, LsSpoolRec* sp,
                               LsFilamentRec* fil, LsVendorRec* ven);
// Closes the cached card file handle (before removals, SD card changes).
void localStorageFileClose();
bool localStorageWipeJournal();
// True while the inventory is still loading from the card in the background.
bool localStorageLoading();
void localStorageTick();
bool localStorageSleepReady();

// Appends an encoded journal entry under the lock and applies it to the
// in-memory store. Any task may call this.
LsStatus localStorageAppendEntry(const uint8_t* entry, size_t len);

// Test build routes (behind GATE_MAINT): pending flags carried out by the loop.
bool localStorageTestRequestSetup();
bool localStorageTestRequestNew();
bool localStorageTestRequestState();
size_t localStorageTestJson(char* out, size_t n);

// History events (verlauf): current file and read access for the web API.
uint32_t localInventoryHistoryUsed();
// Writes the history as comma separated JSON objects (for the export).
bool localExportHistory(void* ctx, LsExportSink sink, void* sink_ctx);
bool localInventoryHistoryRead(uint32_t index, LsHistoryEvent* out);

// ---- filament catalog on the card (P4) ----
struct LocalCatalogInfo {
  bool present;
  uint32_t entries;
  uint32_t pairs;
  uint32_t build_time;
  uint32_t payload_crc;
};
// Creates the read-handshake semaphores; called by allocStorage().
bool localCatalogInit();
// The loop half of the catalog: parked reads and the one-time scan.
void localCatalogTick();
void localCatalogScanIfNeeded();
void localCatalogResetScan();
// The storage I/O (initIo() sets it); exposed for local_catalog_hw.cpp.
LsIo* localStorageIo();
void localCatalogRefresh();
LocalCatalogInfo localCatalogInfo();
// Web upload (loop task): the file arrives in chunks; the header is written
// last, so an aborted upload leaves the previous catalog active.
bool localCatalogUploadBegin(uint32_t total_len);
bool localCatalogUploadChunk(const uint8_t* data, uint32_t len);
bool localCatalogUploadEnd(bool aborted);
// Emulator I/O: reads a block of the active catalog file. Called from a
// worker; the loop performs the card read in localStorageTick().
bool localCatalogReadSync(uint32_t off, uint8_t* buf, uint32_t len);

// Base address for the spool url field (label QR links), without a trailing
// slash. Stored ls_base or http://<ip> while the WiFi has an address.
size_t localInventoryBaseUrl(char* out, size_t n);

// Direct access for the web pages on the loop task (list, export, state box).
// Lock before touching the store; unlock when done.
void localInventoryLock();
void localInventoryUnlock();
void localStorageLockRaw();
void localStorageUnlockRaw();
LsStore* localInventoryStore();
LsStorage* localInventoryDev();
LsArchiveIndex* localInventoryArchive();
struct LocalStatusInfo {
  bool ready;
  bool card;
  bool loading;
  bool dirty;
  bool card_failed;
  uint32_t seq;
  uint32_t last_stand_seq;
  bool slot_valid[2];
  uint32_t slot_seq[2];
  uint8_t buffer_pct;
  uint32_t archive_count;
  uint32_t hist_used;
  char errors[5][5];
  uint32_t error_times[5];
  uint8_t error_count;
};
LocalStatusInfo localInventoryStatus();
// Last LS error code from the local emulator, empty when none.
void localInventoryLastErrorCode(char out[6]);
bool localInventorySetAck(uint32_t seq, const char* name);
// Test build: corrupt the active catalog header to force LS-11.
bool localStorageTestCorruptCatalog();
bool localStorageTestCorruptStands();
bool localStorageTestFailWrite(uint8_t mode);
// Before an OTA update: write a fresh export slot and a fresh stand as its
// own step (C-19). Start it, poll the status, and upload when done.
void localInventoryPrepareOta();
void localInventoryOtaPrepareStart();
// state: 0 idle, 1 running, 2 done, 3 failed
uint8_t localInventoryOtaPrepareStatus(uint8_t* pct);
// Validates an export JSON and starts writing it as a new stand (P2 import).
LsStatus localInventoryImportJson(const char* json, size_t len, char* err, size_t err_size);
// Import a backup from a JSON file on the card (uploaded to /spoolmanscale/).
LsStatus localInventoryImportFile(const char* path, char* err, size_t err_size);

// Card cold-data port for the local Spoolman emulator (cold fields and comments).
bool localInventoryColdLoad(void* ctx, uint8_t type, int slot, void* rec);
bool localInventoryColdSave(void* ctx, uint8_t type, int slot, const void* rec);
const char* localInventoryCommentGet(void* ctx, uint8_t type, int slot);
bool localInventoryCommentSet(void* ctx, uint8_t type, int slot, const char* text);
const char* localInventoryArchiveCommentGet(void* ctx, uint32_t slot, uint8_t which);
// The weiche (spoolman_api.cpp) asks the local store for a Spoolman request.
// Runs under the storage lock; status is written to *status.
bool localStorageHandle(const LsSpoolmanReq& req, char* out, size_t out_size, int* status);
// Archive helper checks for the weiche (local_archive_hw.cpp): N-10 stale
// rev_seq (409 LS-19) and preflight before a combined patch (LS-18 etc).
int localArchiveConflict(uint32_t id, const uint8_t* body, size_t len,
                         char* out, size_t n);
int localArchivePreflight(uint32_t id, char* out, size_t n);

// Active (non archived) spool count for the connection screen.
int32_t localStorageActiveSpoolCount();
// Highest active spool id, 0 for an empty inventory (list stamp witness).
int32_t localStorageWitnessSpoolId();
