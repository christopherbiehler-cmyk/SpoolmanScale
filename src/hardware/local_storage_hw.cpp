#include "hardware/local_storage_hw.h"

#include <Arduino.h>
#include <SD.h>
#include <errno.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <string.h>

#include "app/app_state.h"
#include "hardware/display_power.h"
#include "hardware/sd_logger.h"
#include "services/backend_job.h"
#include "services/data_layout.h"
#include "services/local_spoolman.h"
#include "services/local_store_internal.h"
#include "services/prefs_store.h"
#include "web/web_access.h"

static const esp_partition_t* s_part = nullptr;
static LsIo s_io;
static LsStore* s_store = nullptr;
static LsArchiveIndex* s_arch = nullptr;
static LsStorage* s_dev = nullptr;
static SemaphoreHandle_t s_lock = nullptr;
static volatile bool s_inited = false;
static volatile uint8_t s_pending = 0;  // 0 none, 1 setup, 2 state write
static volatile bool s_test_calm = false;
static volatile LocalStorageState s_act_state = LS_ACT_IDLE;
static volatile uint8_t s_act_req = 0;  // 0 none, 1 activate, 2 adopt yes, 3 adopt no
static volatile uint32_t s_found_count = 0;
static int s_last_boot = 0;
static char s_card_id[LS_INV_ID_CHARS + 1u] = "";
#define LS_NVS_INV_ID "ls_inv_id"

// ---- esp_partition callbacks over the 64 KB journal region ----

static bool hwFlashRead(void* ctx, uint32_t off, uint8_t* buf, uint32_t len) {
  (void)ctx;
  if (!s_part || off > DATA_LOCAL_BUFFER_BYTES || len > DATA_LOCAL_BUFFER_BYTES - off) return false;
  return esp_partition_read(s_part, DATA_LOCAL_BUFFER_OFFSET + off, buf, len) == ESP_OK;
}

static bool hwFlashWrite(void* ctx, uint32_t off, const uint8_t* buf, uint32_t len) {
  (void)ctx;
  if (!s_part || off > DATA_LOCAL_BUFFER_BYTES || len > DATA_LOCAL_BUFFER_BYTES - off) return false;
  return esp_partition_write(s_part, DATA_LOCAL_BUFFER_OFFSET + off, buf, len) == ESP_OK;
}

static bool hwFlashErase(void* ctx, uint32_t sector) {
  (void)ctx;
  if (!s_part || sector >= LS_FLASH_SECTORS) return false;
  return esp_partition_erase_range(s_part, DATA_LOCAL_BUFFER_OFFSET + sector * LS_FLASH_SECTOR_BYTES,
                                   LS_FLASH_SECTOR_BYTES) == ESP_OK;
}

// ---- SD card callbacks (fixed size files, mode "r+") ----

static bool hwDirEnsure(void* ctx, const char* path) {
  (void)ctx;
  if (SD.exists(path)) return true;
  return SD.mkdir(path);
}

static bool hwFileExists(void* ctx, const char* path) {
  (void)ctx;
  return SD.exists(path);
}

static bool hwFileCreate(void* ctx, const char* path, uint32_t size) {
  (void)ctx;
  // Only a file that does not exist is created, with FILE_WRITE; an existing
  // inventory file is never opened that way (it would be cut to zero).
  if (SD.exists(path)) return false;
  if (!s_dev) return false;
  File f = SD.open(path, FILE_WRITE);
  if (!f) return false;
  memset(s_dev->load_buf, 0, LS_STATE_PIECE_BYTES);
  uint32_t left = size;
  bool ok = true;
  while (left > 0) {
    const uint32_t n = left > LS_STATE_PIECE_BYTES ? LS_STATE_PIECE_BYTES : left;
    if (f.write(s_dev->load_buf, n) != n) { ok = false; break; }
    left -= n;
  }
  f.close();
  return ok;
}

static bool hwFileSize(void* ctx, const char* path, uint32_t* out) {
  (void)ctx;
  File f = SD.open(path, "r+");
  if (!f) return false;
  if (out) *out = (uint32_t)f.size();
  f.close();
  return true;
}

static bool hwFileRead(void* ctx, const char* path, uint32_t off, uint8_t* buf, uint32_t len) {
  (void)ctx;
  File f = SD.open(path, "r+");
  if (!f) return false;
  const bool ok = f.seek(off) && f.read(buf, len) == (int)len;
  f.close();
  return ok;
}

static bool hwFileWrite(void* ctx, const char* path, uint32_t off, const uint8_t* buf, uint32_t len) {
  (void)ctx;
  File f = SD.open(path, "r+");
  if (!f) return false;
  const bool ok = f.seek(off) && f.write(buf, len) == (int)len;
  f.close();
  return ok;
}

static bool initIo() {
  s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL);
  if (!s_part) return false;
  if (s_part->size < DATA_LOCAL_BUFFER_OFFSET + DATA_LOCAL_BUFFER_BYTES) return false;
  memset(&s_io, 0, sizeof(s_io));
  s_io.flash_read = hwFlashRead;
  s_io.flash_write = hwFlashWrite;
  s_io.flash_erase = hwFlashErase;
  s_io.dir_ensure = hwDirEnsure;
  s_io.file_exists = hwFileExists;
  s_io.file_create = hwFileCreate;
  s_io.file_size = hwFileSize;
  s_io.file_read = hwFileRead;
  s_io.file_write = hwFileWrite;
  s_io.card_present = sd_available;
  return true;
}

static bool allocStorage() {
  if (s_store) return true;
  s_lock = xSemaphoreCreateMutex();
  if (!s_lock) return false;
  s_store = (LsStore*)heap_caps_malloc(sizeof(LsStore), MALLOC_CAP_SPIRAM);
  s_arch = (LsArchiveIndex*)heap_caps_malloc(sizeof(LsArchiveIndex), MALLOC_CAP_SPIRAM);
  s_dev = (LsStorage*)heap_caps_malloc(sizeof(LsStorage), MALLOC_CAP_SPIRAM);
  if (!s_store || !s_arch || !s_dev) return false;
  memset(s_store, 0, sizeof(LsStore));
  memset(s_arch, 0, sizeof(LsArchiveIndex));
  memset(s_dev, 0, sizeof(LsStorage));
  return true;
}

static void readCardInventoryId(char* out, size_t n) {
  out[0] = '\0';
  for (uint8_t slot = 0; slot < 2 && !out[0]; slot++) {
    char pth[64];
    lsPathState(slot, pth, sizeof(pth));
    uint8_t hdr[LS_ST_DATA];
    if (!s_io.file_exists(s_io.ctx, pth)) continue;
    if (!s_io.file_read(s_io.ctx, pth, 0, hdr, sizeof(hdr))) continue;
    if (lsGetU32(hdr + LS_ST_OFF_MAGIC) != LS_STATE_MAGIC) continue;
    if (hdr[LS_ST_OFF_VERSION] != LS_FORMAT_VERSION) continue;
    memcpy(out, hdr + LS_ST_OFF_INV, LS_INV_ID_CHARS);
    out[LS_INV_ID_CHARS] = '\0';
  }
  (void)n;
}

// Reads the spool count hint from info.json on the card (0 when unreadable).
static uint32_t readCardCount() {
  uint8_t buf[LS_INFO_FILE_BYTES];
  if (!s_io.file_exists(s_io.ctx, LS_PATH_INFO)) return 0;
  if (!s_io.file_read(s_io.ctx, LS_PATH_INFO, 0, buf, sizeof(buf))) return 0;
  buf[sizeof(buf) - 1] = '\0';
  const char* p = strstr((const char*)buf, "\"spools\":");
  if (!p) return 0;
  return (uint32_t)strtoul(p + 9, nullptr, 10);
}

static LocalStorageState mapBootStatus(LsStatus st) {
  if (st == LS_OK) return LS_ACT_DONE;
  if (st == LS_ERR_NO_CARD) return LS_ACT_NO_CARD;
  return LS_ACT_ERROR;
}

// Boots the card's inventory under the id kept in NVS (or, when adopting,
// under the id found on the card).
static LocalStorageState bootOwned(const char* id) {
  LsBootCfg cfg = { id, (uint32_t)millis() };
  const LsStatus st = lsStorageBoot(&s_io, s_store, s_arch, cfg, s_dev);
  s_last_boot = (int)st;
  s_inited = (st == LS_OK);
  return mapBootStatus(st);
}

// The activation step, run from the loop (tick), never from an event handler.
static void runActivate() {
  if (!sd_available) { s_act_state = LS_ACT_NO_CARD; return; }
  if (s_inited && s_dev) { s_act_state = LS_ACT_DONE; return; }
  if (!allocStorage() || !initIo()) { s_act_state = LS_ACT_ERROR; s_last_boot = (int)LS_ERR_BAD_ARG; return; }
  if (esp_reset_reason() == ESP_RST_BROWNOUT) logSD("LS W reset_reason=brownout");
  s_card_id[0] = '\0';
  if (lsStorageCardHasInventory(&s_io)) {
    readCardInventoryId(s_card_id, sizeof(s_card_id));
    const String kept = prefsGetString(LS_NVS_INV_ID, "");
    if (kept.length() == LS_INV_ID_CHARS && s_card_id[0] && kept == s_card_id) {
      s_act_state = bootOwned(s_card_id);
      return;
    }
    s_found_count = readCardCount();
    s_act_state = LS_ACT_FOUND;
    return;
  }
  const uint64_t bits = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
  const LsStatus st = lsStorageSetup(&s_io, s_store, s_arch, bits, s_dev);
  s_last_boot = (int)st;
  if (st != LS_OK) { s_inited = false; s_act_state = mapBootStatus(st); return; }
  s_inited = true;
  prefsPutString(LS_NVS_INV_ID, s_store->inventory_id);
  s_act_state = LS_ACT_DONE;
}

static bool doSetup() {
  if (s_inited && s_dev) return true;
  if (!allocStorage()) return false;
  if (!initIo()) return false;
  if (esp_reset_reason() == ESP_RST_BROWNOUT) {
    logSD("LS W reset_reason=brownout");
  }
  LsStatus st;
  if (s_io.card_present && lsStorageCardHasInventory(&s_io)) {
    char id[LS_INV_ID_CHARS + 1u];
    readCardInventoryId(id, sizeof(id));
    LsBootCfg cfg = { id, (uint32_t)millis() };
    st = lsStorageBoot(&s_io, s_store, s_arch, cfg, s_dev);
  } else {
    const uint64_t bits = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
    st = lsStorageSetup(&s_io, s_store, s_arch, bits, s_dev);
  }
  s_inited = (st == LS_OK);
  return s_inited;
}

bool localStorageReady() { return s_inited; }
LocalStorageState localStorageState() { return s_act_state; }
uint32_t localStorageFoundCount() { return s_found_count; }
int localStorageLastBoot() { return s_last_boot; }
bool localStorageCardReady() { return sd_available; }
void localStorageRequestActivate() {
  s_act_state = LS_ACT_IDLE;
  s_act_req = 1;
}
void localStorageAdopt(bool yes) { s_act_req = yes ? 2 : 3; }
void localStorageForgetId() { prefsRemoveKey(LS_NVS_INV_ID); }

void localStorageTick() {
  if (s_act_req) {
    const uint8_t req = s_act_req;
    s_act_req = 0;
    if (req == 1) {
      runActivate();
    } else if (req == 2 || req == 3) {
      if (req == 2 && s_card_id[0]) {
        prefsPutString(LS_NVS_INV_ID, s_card_id);
        s_act_state = bootOwned(s_card_id);
      } else {
        s_act_state = LS_ACT_IDLE;
      }
    }
  }
  if (s_pending == 1) {
    s_pending = 0;
    if (!doSetup()) logSD("LS E storage setup failed");
  }
  if (s_pending == 2) {
    s_pending = 0;
    if (s_inited && s_dev && s_lock) {
      xSemaphoreTake(s_lock, portMAX_DELAY);
      if (!s_dev->loading) {
        s_dev->force_write = 1;
        s_test_calm = true;
      }
      xSemaphoreGive(s_lock);
    }
  }
  if (!s_inited || !s_dev || !s_lock) return;
  bool calm = s_test_calm;
  if (!calm) {
    calm = !tag_present && !webBrowserSeenWithin(LS_QUIET_MS) && !backendListBusy() &&
           displayQuietFor(LS_QUIET_MS);
  }
  // One step may carry out card I/O (a 4 KB stand piece, a verify read).
  // A worker calling localStorageAppendEntry() briefly waits for the lock
  // then; keep this critical section short in P3 so append never stalls
  // behind a long verify.
  const uint32_t now = (uint32_t)millis();
  xSemaphoreTake(s_lock, portMAX_DELAY);
  lsStorageStep(s_dev, calm, now);
  const bool done = s_dev->wr_phase == LS_WR_IDLE && !s_dev->loading;
  xSemaphoreGive(s_lock);
  if (done && s_test_calm) s_test_calm = false;
}

bool localStorageSleepReady() {
  if (s_pending) return false;
  if (!s_inited || !s_dev) return true;
  return s_dev->wr_phase == LS_WR_IDLE && !s_dev->loading && s_dev->import_store == nullptr;
}

LsStatus localStorageAppendEntry(const uint8_t* entry, size_t len) {
  if (!s_inited || !s_dev || !s_lock) return LS_ERR_BAD_ARG;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  LsStatus st = lsStorageJournalAppend(s_dev, entry, len);
  if (st == LS_OK) st = lsStoreApplyEntry(s_dev->store, entry, len);
  xSemaphoreGive(s_lock);
  return st;
}

bool localStorageTestRequestSetup() {
  if (s_pending == 0) s_pending = 1;
  return true;
}

bool localStorageTestRequestState() {
  if (!s_inited || !s_dev) return false;
  if (s_pending == 0) s_pending = 2;
  return true;
}

static bool commitRaw(void* ctx, const uint8_t* entry, size_t len) {
  (void)ctx;
  if (!s_dev) return false;
  LsStatus st = lsStorageJournalAppend(s_dev, entry, len);
  if (st == LS_OK) st = lsStoreApplyEntry(s_dev->store, entry, len);
  return st == LS_OK;
}

bool localStorageHandle(const LsSpoolmanReq& req, char* out, size_t out_size, int* status) {
  if (!s_inited || !s_dev || !s_lock || !status) return false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  LsSpoolmanCtx ctx = { s_dev->store, s_dev->archive, commitRaw, nullptr };
  const int code = lsSpoolmanHandle(ctx, req, out, out_size);
  xSemaphoreGive(s_lock);
  *status = code;
  return true;
}

int32_t localStorageActiveSpoolCount() {
  if (!s_inited || !s_dev || !s_lock) return -1;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  int32_t count = 0;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    if (lsRecordEmpty(s_dev->store->spools[i])) continue;
    LsSpoolRec s;
    if (lsStoreGetSpool(s_dev->store, (int)i, s) == LS_OK && !s.archived) count++;
  }
  xSemaphoreGive(s_lock);
  return count;
}

int32_t localStorageWitnessSpoolId() {
  if (!s_inited || !s_dev || !s_lock) return 0;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  int32_t max_id = 0;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    if (lsRecordEmpty(s_dev->store->spools[i])) continue;
    LsSpoolRec s;
    if (lsStoreGetSpool(s_dev->store, (int)i, s) == LS_OK && !s.archived && (int32_t)s.id > max_id)
      max_id = (int32_t)s.id;
  }
  xSemaphoreGive(s_lock);
  return max_id;
}

size_t localStorageTestJson(char* out, size_t n) {
  if (!out || n == 0) return 0;
  if (!s_inited || !s_dev || !s_lock) {
    return (size_t)snprintf(out, n, "{\"inited\":false,\"pending\":%u}", (unsigned)s_pending);
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const bool writing = s_dev->wr_phase != LS_WR_IDLE;
  const bool loading = s_dev->loading != 0;
  const bool dirty = s_dev->store && s_dev->store->seq > s_dev->last_stand_seq;
  const uint32_t seq = s_dev->store ? s_dev->store->seq : 0;
  const uint32_t stand = s_dev->last_stand_seq;
  const int boot = (int)s_dev->boot_status;
  const int phase = (int)s_dev->wr_phase;
  const int failed = (int)s_dev->card_failed;
  xSemaphoreGive(s_lock);
  return (size_t)snprintf(out, n,
    "{\"inited\":true,\"loading\":%s,\"writing\":%s,\"msg\":\"%s\",\"boot\":%d,"
    "\"phase\":%d,\"seq\":%u,\"stand_seq\":%u,\"dirty\":%s,\"card_failed\":%d}",
    loading ? "true" : "false", writing ? "true" : "false",
    writing ? "schreibe Stand" : "", boot, phase, (unsigned)seq, (unsigned)stand,
    dirty ? "true" : "false", failed);
}
