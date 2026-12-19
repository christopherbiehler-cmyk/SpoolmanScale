#include "hardware/local_storage_hw.h"
#include "hardware/local_export_hw.h"
#include <Arduino.h>
#include <SD.h>
#include <WiFi.h>
#include <errno.h>
#include <math.h>
#include <esp_heap_caps.h>
#include <esp_partition.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <stdio.h>
#include <time.h>
#include <string.h>
#include "app/app_state.h"
#include "hardware/display_power.h"
#include "hardware/sd_logger.h"
#include "services/backend_job.h"
#include "services/data_layout.h"
#include "services/local_spoolman.h"
#include "services/local_export.h"
#include "services/local_archive.h"
#include "services/local_import.h"
#include "services/local_spoolman_json.h"
#include "services/local_store_internal.h"
#include "services/loop_task.h"
#include "services/prefs_store.h"
#include "web/web_access.h"
#include "web/web_jobs.h"
static const esp_partition_t* s_part = nullptr;
static LsIo s_io;
static LsStore* s_store = nullptr;
static LsArchiveIndex* s_arch = nullptr;
static LsStorage* s_dev = nullptr;
static SemaphoreHandle_t s_lock = nullptr;
static volatile uint32_t s_store_readers = 0;
static volatile bool s_inited = false;
static volatile uint8_t s_pending = 0;  // 0 none, 1 setup, 2 state write
static volatile bool s_test_calm = false;
static volatile LocalStorageState s_act_state = LS_ACT_IDLE;
static volatile uint8_t s_act_req = 0;  // 0 none, 1 activate, 2 adopt yes, 3 adopt no
static volatile uint32_t s_found_count = 0;
static int s_last_boot = 0;
static char s_card_id[LS_INV_ID_CHARS + 1u] = "";
#define LS_NVS_INV_ID "ls_inv_id"
static volatile bool s_test_fail_write = false, s_test_fail_journal = false;
static volatile bool s_web_seen = false;
static volatile uint32_t s_scan_pause_until_ms = 0;
#define LS_LOAD_ON_PAD_G 50.0f
#define LS_SCAN_PAUSE_MS 1000u
#define LS_HTTP_PATCH_MAX 6144u

static bool localHardBusy() {
  const bool load = scale_ready && fabsf(scale_weight_g) >= LS_LOAD_ON_PAD_G;
  return tag_present || load;
}
static bool s_logged_card_fail = false;
static char* s_patch_buf = nullptr;
static volatile bool s_arch_req = false;
static uint32_t s_arch_id = 0;
static uint8_t s_arch_op = 0;  // 1 archive, 2 restore, 3 delete archived
static char* s_arch_out = nullptr;
static LsSpoolRec* s_arch_rd_sp = nullptr;
static LsFilamentRec* s_arch_rd_fil = nullptr;
static LsVendorRec* s_arch_rd_ven = nullptr;
static size_t s_arch_out_size = 0;
static int s_arch_status = 500;
static SemaphoreHandle_t s_arch_done = nullptr;
static SemaphoreHandle_t s_arch_mtx = nullptr;
struct LocalErrEv { char code[5]; uint32_t at; };
static LocalErrEv s_err_ring[5];
static uint8_t s_err_head = 0;
static uint8_t s_err_count = 0;
static void noteErr(const char* code) {
  if (!code || !code[0]) return;
  LocalErrEv& e = s_err_ring[s_err_head];
  snprintf(e.code, sizeof(e.code), "%s", code);
  const time_t t = time(nullptr);
  e.at = t > 1000000000 ? (uint32_t)t : 0;
  s_err_head = (uint8_t)((s_err_head + 1u) % 5u);
  if (s_err_count < 5) s_err_count++;
}
void localInventoryLastErrorCode(char out[6]) {
  if (!out) return;
  out[0] = '\0';
  if (s_err_count == 0) return;
  const uint8_t idx = (uint8_t)((s_err_head + 4u) % 5u);
  memcpy(out, s_err_ring[idx].code, 5);
  out[5] = '\0';
}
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
static bool hwDirEnsure(void* ctx, const char* path) {
  (void)ctx;
  if (SD.exists(path)) return true;
  return SD.mkdir(path);
}
static bool hwFileExists(void* ctx, const char* path) {
  (void)ctx;
  return SD.exists(path);
}
static File s_cache;
static char s_cache_path[64];
static bool s_cache_open = false;
static File* hwFile(const char* path) {
  if (s_cache_open && strcmp(s_cache_path, path) == 0) return &s_cache;
  if (s_cache_open) {
    s_cache.close();
    s_cache_open = false;
  }
  s_cache = SD.open(path, "r+");
  if (!s_cache) return nullptr;
  snprintf(s_cache_path, sizeof(s_cache_path), "%s", path);
  s_cache_open = true;
  return &s_cache;
}
static void hwFileClose() { if (s_cache_open) { s_cache.close(); s_cache_open = false; } }
static bool hwFileCreate(void* ctx, const char* path, uint32_t size) {
  (void)ctx;
  if (SD.exists(path)) return false;
  if (!s_dev) return false;
  if (s_cache_open && strcmp(s_cache_path, path) == 0) hwFileClose();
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
  f.close(); return ok;
}
static bool hwFileSize(void* ctx, const char* path, uint32_t* out) {
  (void)ctx;
  File* f = hwFile(path);
  if (!f) return false;
  if (out) *out = (uint32_t)f->size();
  return true;
}
static bool hwFileRead(void* ctx, const char* path, uint32_t off, uint8_t* buf, uint32_t len) {
  (void)ctx;
  File* f = hwFile(path);
  if (!f) return false;
  return f->seek(off) && f->read(buf, len) == (int)len;
}
static bool hwFileWrite(void* ctx, const char* path, uint32_t off, const uint8_t* buf, uint32_t len) {
  (void)ctx;
  if (s_test_fail_write) return false;
  File* f = hwFile(path);
  if (!f) return false;
  const bool ok = f->seek(off) && f->write(buf, len) == (int)len;
  // W2: flush and close every bundle so the next read sees the card and a
  // sleep or restart never leaves an open dirty handle behind.
  if (ok) f->flush();
  hwFileClose();
  return ok;
}
static bool hwFileRemove(void* ctx, const char* path) {
  (void)ctx;
  if (s_cache_open && strcmp(s_cache_path, path) == 0) hwFileClose();
  return SD.remove(path);
}
static bool hwFileRename(void* ctx, const char* from, const char* to) {
  (void)ctx;
  if (s_cache_open && (strcmp(s_cache_path, from) == 0 || strcmp(s_cache_path, to) == 0)) hwFileClose();
  if (!SD.exists(from)) return false;
  if (!SD.exists(to)) return SD.rename(from, to);
  // FatFs refuses to rename over an existing name. Keep the active file as
  // *.old until the staged file replaced it, so a power cut between the two
  // renames never loses both; lsStorageBoot promotes *.new or restores *.old
  // when an active file is missing.
  char bak[80];
  snprintf(bak, sizeof(bak), "%s.old", to);
  if (SD.exists(bak) && !SD.remove(bak)) return false;
  if (SD.exists(to) && !SD.rename(to, bak)) return false;
  if (!SD.rename(from, to)) {
    if (SD.exists(bak)) (void)SD.rename(bak, to);
    return false;
  }
  if (SD.exists(bak)) (void)SD.remove(bak);
  return true;
}
LsIo* localStorageIo() { return &s_io; }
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
  s_io.file_remove = hwFileRemove;
  s_io.file_rename = hwFileRename;
  s_io.card_present = sd_available;
  return true;
}
static bool allocStorage() {
  if (s_store) return true;
  s_lock = xSemaphoreCreateMutex();
  if (!s_lock) return false;
  if (!localCatalogInit()) return false;
  s_arch_done = xSemaphoreCreateBinary();
  s_arch_mtx = xSemaphoreCreateMutex();
  if (!s_arch_done || !s_arch_mtx) return false;
  s_store = (LsStore*)heap_caps_malloc(sizeof(LsStore), MALLOC_CAP_SPIRAM);
  s_arch = (LsArchiveIndex*)heap_caps_malloc(sizeof(LsArchiveIndex), MALLOC_CAP_SPIRAM);
  s_dev = (LsStorage*)heap_caps_malloc(sizeof(LsStorage), MALLOC_CAP_SPIRAM);
  if (!s_store || !s_arch || !s_dev) return false;
  memset(s_store, 0, sizeof(LsStore));
  memset(s_arch, 0, sizeof(LsArchiveIndex));
  memset(s_dev, 0, sizeof(LsStorage));
  if (!s_patch_buf) {
    s_patch_buf = (char*)heap_caps_malloc(2u * LS_HTTP_PATCH_MAX, MALLOC_CAP_SPIRAM);
    if (!s_patch_buf) return false;
  }
  return true;
}

static LsCardProbeInfo probeCard(const char* expected) {
  LsCardProbeInfo pr = {};
  for (int attempt = 0; attempt < 3; attempt++) {
    pr = lsStorageProbeCard(&s_io, expected);
    if (pr.state != LS_CARD_UNREADABLE) break;
    delay(25);
  }
  return pr;
}

static void cardErrorState(int boot) {
  s_last_boot = boot;
  s_act_state = LS_ACT_ERROR;
  s_inited = false;
}
static uint32_t readCardCount() {
  uint8_t buf[LS_INFO_FILE_BYTES];
  if (!s_io.file_exists(s_io.ctx, LS_PATH_INFO)) return 0;
  if (!s_io.file_read(s_io.ctx, LS_PATH_INFO, 0, buf, sizeof(buf))) return 0;
  buf[sizeof(buf) - 1] = '\0';
  const char* p = strstr((const char*)buf, "\"spools\":");
  if (!p) return 0;
  return (uint32_t)strtoul(p + 9, nullptr, 10);
}

static uint32_t s_stand_seen_seq = 0;
static LsStore* s_import_old = nullptr;
#define HIST_Q_MAX 8u
static LsHistoryEvent s_hist_q[HIST_Q_MAX];
static uint8_t s_hist_head = 0;
static uint8_t s_hist_count = 0;
static uint8_t s_cur_source = LS_SOURCE_WEB;
static void histDrain();
static bool s_load_was = false;
bool localStorageTestFailWrite(uint8_t mode) {
  s_test_fail_write = (mode == 1);
  s_test_fail_journal = (mode == 2);
  const bool on = (mode != 0);
  if (!on && s_inited && s_dev && s_lock) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    s_dev->card_failed = 0;
    s_dev->wr_failures = 0;
    s_dev->wr_phase = LS_WR_IDLE;
    s_logged_card_fail = false;
    xSemaphoreGive(s_lock);
  }
  return true;
}

bool localStorageTestCorruptStands() {
  if (!s_inited || !s_io.file_write) return false;
  logSD("LS E LS-06 stands corrupted by test route");
  return lsArchiveTestCorruptStands(s_dev);
}
static void importArchiveAbort() {
  if (!s_dev) return;
  lsStorageImportStageAbort(s_dev);
}

static bool importArchivePrepare() {
  if (!s_dev || !s_io.file_rename) return false;
  return lsStorageImportStagePrepare(s_dev) == LS_OK;
}

static LsStatus finishImport(const LsStatus st, LsStore* ns, char* err, size_t err_size) {
  if (st == LS_OK && !lsStorageImportBegin(s_dev, ns)) {
    heap_caps_free(ns);
    importArchiveAbort();
    localInventoryUnlock();
    if (err && err_size) snprintf(err, err_size, "busy");
    return LS_ERR_BUSY;
  }
  if (st == LS_OK) {
    s_import_old = s_dev->store;
    logSD("Import: validated, writing new stand");
  } else {
    importArchiveAbort();
  }
  localInventoryUnlock();
  return st;
}

static bool importBusy(char* err, size_t err_size) {
  if (!s_dev->loading && s_dev->wr_phase == LS_WR_IDLE && !s_dev->import_store &&
      !s_dev->card_failed && s_store_readers == 0) return false;
  if (err && err_size) snprintf(err, err_size, "busy");
  return true;
}

LsStatus localInventoryImportJson(const char* json, size_t len, char* err, size_t err_size) {
  if (err && err_size) err[0] = '\0';
  if (!s_inited || !s_dev || !s_lock) return LS_ERR_BAD_ARG;
  localInventoryLock();
  if (importBusy(err, err_size)) { localInventoryUnlock(); return LS_ERR_BUSY; }
  if (!importArchivePrepare()) {
    localInventoryUnlock();
    if (err && err_size) snprintf(err, err_size, "archive tmp");
    return LS_ERR_CARD_BAD;
  }
  LsStore* ns = nullptr;
  LsImportIn in = { json, len, s_dev, err, err_size };
  const LsStatus st = localImportFromJson(in, &ns);
  return finishImport(st, ns, err, err_size);
}

static size_t importFileRead(void* ctx, char* buf, size_t cap) {
  File* f = (File*)ctx;
  return (size_t)f->read((uint8_t*)buf, cap);
}

static bool importFileRewind(void* ctx) {
  File* f = (File*)ctx;
  return f->seek(0);
}

LsStatus localInventoryImportFile(const char* path, char* err, size_t err_size) {
  if (err && err_size) err[0] = '\0';
  if (!s_inited || !s_dev || !s_lock || !path) return LS_ERR_BAD_ARG;
  localInventoryLock();
  if (importBusy(err, err_size)) { localInventoryUnlock(); return LS_ERR_BUSY; }
  if (!importArchivePrepare()) {
    localInventoryUnlock();
    if (err && err_size) snprintf(err, err_size, "archive tmp");
    return LS_ERR_CARD_BAD;
  }
  File f = SD.open(path, FILE_READ);
  if (!f) {
    importArchiveAbort();
    localInventoryUnlock();
    if (err && err_size) snprintf(err, err_size, "open");
    return LS_ERR_IO;
  }
  LsImportStream in = { &f, importFileRead, importFileRewind };
  LsStore* ns = nullptr;
  const LsStatus st = localImportFromStream(in, s_dev, err, err_size, &ns);
  f.close();
  return finishImport(st, ns, err, err_size);
}
static LocalStorageState mapBootStatus(LsStatus st) {
  if (st == LS_OK) return LS_ACT_DONE;
  if (st == LS_ERR_NO_CARD) return LS_ACT_NO_CARD;
  return LS_ACT_ERROR;
}
static LocalStorageState bootOwned(const char* id) {
  LsBootCfg cfg = { id, (uint32_t)millis() };
  const LsStatus st = lsStorageBoot(&s_io, s_store, s_arch, cfg, s_dev);
  s_last_boot = (int)st;
  s_inited = (st == LS_OK);
  localCatalogResetScan();
  if (st == LS_ERR_NO_CARD) logSD("LS E LS-02 card missing at start");
  else if (st == LS_ERR_CARD_BAD) logSD("LS E LS-03 card not readable");
  else if (st == LS_ERR_NO_STAND) logSD("LS E LS-06 no valid stand");
  else if (st == LS_ERR_FOREIGN) logSD("LS E LS-08 foreign journal preserved");
  else if (st == LS_ERR_FORMAT_NEWER) logSD("LS E LS-12 firmware too old");
  else if (st == LS_ERR_FORMAT_OLD) logSD("LS E older format");
  return mapBootStatus(st);
}
static void runActivate() {
  if (!sd_available) { s_act_state = LS_ACT_NO_CARD; return; }
  if (s_inited && s_dev) { s_act_state = LS_ACT_DONE; return; }
  if (!allocStorage() || !initIo()) { s_act_state = LS_ACT_ERROR; s_last_boot = (int)LS_ERR_BAD_ARG; return; }
  if (esp_reset_reason() == ESP_RST_BROWNOUT) logSD("LS W reset_reason=brownout");
  s_card_id[0] = '\0';
  const String kept = prefsGetString(LS_NVS_INV_ID, "");
  char expected[LS_INV_ID_CHARS + 1u] = "";
  if (kept.length() == LS_INV_ID_CHARS) snprintf(expected, sizeof(expected), "%s", kept.c_str());
  LsCardProbeInfo pr = probeCard(expected);
  if (pr.state == LS_CARD_UNREADABLE) { logSD("LS E LS-03 card not readable"); cardErrorState(LS_ERR_CARD_BAD); return; }
  if (pr.state == LS_CARD_NEWER) { logSD("LS E LS-12 firmware too old"); cardErrorState(LS_ERR_FORMAT_NEWER); return; }
  if (pr.state == LS_CARD_OLDER) { logSD("LS E older format"); cardErrorState(LS_ERR_FORMAT_OLD); return; }
  if (pr.state == LS_CARD_BROKEN) { logSD("LS E LS-06 marker without valid stand"); cardErrorState(LS_ERR_NO_STAND); return; }
  if (pr.state == LS_CARD_OWN) { s_act_state = bootOwned(pr.inventory_id); return; }
  if (pr.state == LS_CARD_FOREIGN) {
    snprintf(s_card_id, sizeof(s_card_id), "%s", pr.inventory_id);
    s_found_count = readCardCount();
    s_act_state = LS_ACT_FOUND;
    return;
  }
  const uint64_t bits = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
  LsStatus st = lsStorageSetup(&s_io, s_store, s_arch, bits, s_dev);
  if (st == LS_OK && !lsStorageJournalPrepare(s_dev)) st = LS_ERR_CARD_BAD;
  s_last_boot = (int)st;
  if (st != LS_OK) {
    if (st == LS_ERR_FOREIGN) logSD("LS E LS-08 foreign journal preserved");
    else if (st == LS_ERR_NO_CARD) logSD("LS E LS-02 card missing at start");
    else logSD("LS E storage setup failed");
    s_inited = false; s_act_state = LS_ACT_ERROR; return;
  }
  s_inited = true;
  localCatalogResetScan();
  prefsPutString(LS_NVS_INV_ID, s_store->inventory_id);
  s_act_state = LS_ACT_DONE;
}
static bool doSetup() {
  if (s_inited && s_dev) return true;
  if (!allocStorage()) return false;
  if (!initIo()) return false;
  if (esp_reset_reason() == ESP_RST_BROWNOUT) { logSD("LS W reset_reason=brownout"); }
  LsStatus st = LS_OK;
  bool fresh = false;
  const String kept = prefsGetString(LS_NVS_INV_ID, "");
  char expected[LS_INV_ID_CHARS + 1u] = "";
  if (kept.length() == LS_INV_ID_CHARS) snprintf(expected, sizeof(expected), "%s", kept.c_str());
  LsCardProbeInfo pr = probeCard(expected);
  if (pr.state == LS_CARD_OWN) {
    LsBootCfg cfg = { pr.inventory_id, (uint32_t)millis() };
    st = lsStorageBoot(&s_io, s_store, s_arch, cfg, s_dev);
  } else if (pr.state == LS_CARD_NONE) {
    const uint64_t bits = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
    st = lsStorageSetup(&s_io, s_store, s_arch, bits, s_dev);
    fresh = true;
  } else if (pr.state == LS_CARD_UNREADABLE) st = LS_ERR_CARD_BAD;
  else if (pr.state == LS_CARD_NEWER) st = LS_ERR_FORMAT_NEWER;
  else if (pr.state == LS_CARD_OLDER) st = LS_ERR_FORMAT_OLD;
  else if (pr.state == LS_CARD_FOREIGN) st = LS_ERR_FOREIGN;
  else st = LS_ERR_NO_STAND;
  // A boot has not loaded the stand yet (released_seq is still 0), so only a
  // fresh setup starts the journal here; the idle loop prepares after load.
  if (st == LS_OK && fresh && !lsStorageJournalPrepare(s_dev)) st = LS_ERR_CARD_BAD;
  s_last_boot = (int)st;
  s_inited = (st == LS_OK);
  return s_inited;
}
bool localStorageReady() { return s_inited; }
void localStorageFileClose() { hwFileClose(); }
bool localStorageWipeJournal() {
  if (!sd_available || !initIo()) return false;
  return lsStorageJournalWipe(&s_io);
}
bool localStorageLoading() { return s_inited && s_dev && s_dev->loading; }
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
  localCatalogTick();
  localStorageOtaPrepTick();
  if (s_arch_req) {
    if (s_arch_op == 4) {
      s_arch_status = (s_dev && lsStorageArchiveRead(s_dev, s_arch_id, *s_arch_rd_sp, *s_arch_rd_fil, *s_arch_rd_ven) == LS_OK) ? 200 : 500;
    } else {
      histDrain();
      localInventoryLock();
      s_arch_status = lsArchiveOp(s_dev, s_arch_id, s_arch_op, s_arch_out, s_arch_out_size);
      localInventoryUnlock();
    }
    s_arch_req = false;
    xSemaphoreGive(s_arch_done);
  }
  localCatalogScanIfNeeded();
  if (s_act_req) {
    const uint8_t req = s_act_req;
    s_act_req = 0;
    if (req == 1) {
      runActivate();
    } else if (req == 2 || req == 3) {
      if (req == 2 && s_card_id[0]) {
        prefsPutString(LS_NVS_INV_ID, s_card_id);
        s_act_state = bootOwned(s_card_id);
      } else if (req == 2) {
        // Adopt with no usable card id: never leave the screen waiting.
        s_act_state = LS_ACT_ERROR;
      } else {
        s_act_state = LS_ACT_IDLE;
      }
    }
  }
  if (s_pending == 1) {
    s_pending = 0;
    if (!doSetup()) logSD("LS E storage setup failed");
  }
  if (s_pending == 3) {
    s_pending = 0;
    s_test_calm = false;
    s_web_seen = false;
    s_scan_pause_until_ms = 0;
    if (allocStorage() && initIo()) {
      const uint64_t bits = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
      (void)lsStorageJournalWipe(&s_io);  // explicit test "new inventory"
      LsStatus st = lsStorageSetup(&s_io, s_store, s_arch, bits, s_dev);
      if (st == LS_OK && !lsStorageJournalPrepare(s_dev)) st = LS_ERR_CARD_BAD;
      s_inited = (st == LS_OK);
      localCatalogResetScan();
      if (s_inited) prefsPutString(LS_NVS_INV_ID, s_store->inventory_id);
      s_import_old = nullptr;
      s_hist_count = 0;
      s_hist_head = 0;
    }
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
    // The web server runs in this loop, so no request is in flight during a
    // tick; an open page polling every few seconds is not "a request active"
    // (N-03) and must not keep the stand and journal sectors from advancing.
    calm = !tag_present && !backendListBusy() && webJobState() != WJS_RUNNING &&
           displayQuietFor(LS_QUIET_MS);
  }
  const uint32_t now = (uint32_t)millis();
  const bool scan_pause = s_scan_pause_until_ms != 0 &&
      (int32_t)(s_scan_pause_until_ms - now) > 0;
  const bool hard_busy = localHardBusy() || scan_pause;
  const bool web_seen = s_web_seen;
  s_web_seen = false;
  if (hard_busy) calm = false;
  if (web_seen) calm = false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  lsStorageStep(s_dev, calm, now, hard_busy || web_seen);
  static bool s_fb_logged = false;
  if (!s_dev->loading && s_dev->boot_status == LS_OK && s_dev->load_fallback && !s_fb_logged) {
    s_fb_logged = true;
    logSD("LS W stand fallback to other slot");
  }
  const bool done = s_dev->wr_phase == LS_WR_IDLE && !s_dev->loading;
  const bool load_failed = !s_dev->loading && s_dev->boot_status != LS_OK;
  const int load_boot = (int)s_dev->boot_status;
  const uint8_t load_fb = s_dev->load_fallback;
  const uint8_t fail0 = s_dev->load_fail[0], fail1 = s_dev->load_fail[1];
  if (s_dev->abandoned_import) {
    heap_caps_free(s_dev->abandoned_import);
    s_dev->abandoned_import = nullptr;
  }
  if (load_failed && s_inited) {
    s_inited = false;
    s_last_boot = load_boot;
    s_act_state = LS_ACT_ERROR;
  }
  if (s_dev->card_failed && !s_logged_card_fail) {
    s_logged_card_fail = true;
    logSD("LS E LS-04 card writes failed");
  }
  xSemaphoreGive(s_lock);
  if (load_failed) {
    if (load_fb) logSD("LS W stand fallback to other slot");
    logSDf("LS E LS-06 stand load failed A=%u B=%u", (unsigned)fail0, (unsigned)fail1);
    return;
  }
  if (done && s_test_calm) s_test_calm = false;
  if (done && s_dev && s_dev->last_stand_seq != s_stand_seen_seq &&
      s_dev->store && s_dev->store->seq <= s_dev->last_stand_seq) {
    s_stand_seen_seq = s_dev->last_stand_seq;
    const time_t tnow = time(nullptr);
    if (tnow > 1000000000) prefsPutUInt("ls_stand_ts", (uint32_t)tnow);
  }
  if (s_import_old && s_dev && s_dev->store != s_import_old && s_dev->wr_phase == LS_WR_IDLE &&
      s_store_readers == 0) {
    prefsPutString(LS_NVS_INV_ID, s_dev->store->inventory_id);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_dev->store != s_import_old) { heap_caps_free(s_import_old); s_import_old = nullptr; }
    xSemaphoreGive(s_lock);
    logSD("Import: new stand active");
  }
  if (s_dev && s_dev->loading) s_load_was = true;
  else if (s_load_was && s_dev) {
    s_load_was = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool changed = lsArchiveReconcile(s_dev);
    if (changed) { s_dev->force_write = 1; logSD("Archive: duplicate after power cut resolved"); }
    xSemaphoreGive(s_lock);
  }
  if (done) localStorageMaybeDailyExport(calm);
  histDrain();
}
bool localStorageSleepReady() {
  if (s_pending) return false;
  if (!s_inited || !s_dev) return true;
  if (s_dev->loading || s_dev->import_store != nullptr) return false;
  // A normal stand write paused by a tag or load must not keep the scale
  // awake forever; a power cut at any point leaves the older stand valid.
  return s_dev->wr_phase == LS_WR_IDLE || localHardBusy();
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
bool localStorageTestRequestNew() {
  if (s_pending == 0) s_pending = 3;
  return true;
}
bool localStorageTestRequestState() {
  if (!s_inited || !s_dev) return false;
  if (s_pending == 0) s_pending = 2;
  return true;
}
static void histQueue(const LsHistoryEvent& e) {
  if (s_hist_count >= HIST_Q_MAX) return;
  const uint8_t idx = (uint8_t)((s_hist_head + s_hist_count) % HIST_Q_MAX);
  s_hist_q[idx] = e;
  s_hist_count++;
}
static void histNoteSpoolPatch(const LsEntryView& view) {
  const uint8_t* p = view.payload;
  if (!p || view.payload_len < 7 || p[0] != LS_TYPE_SPOOL) return;
  const uint32_t id = lsGetU32(p + 1);
  const uint16_t count = lsGetU16(p + 5);
  const int slot = lsStoreFindSpoolById(s_dev->store, id);
  if (slot < 0) return;
  LsSpoolRec before;
  if (lsStoreGetSpool(s_dev->store, slot, before) != LS_OK) return;
  size_t pos = 7;
  const time_t nowt = time(nullptr);
  for (uint16_t k = 0; k < count && pos + 4 <= view.payload_len; k++) {
    const uint8_t fid = p[pos];
    const uint16_t len = lsGetU16(p + pos + 2);
    pos += 4;
    if (pos + len > view.payload_len) break;
    float beforeV = 0.0f, afterV = 0.0f;
    const bool isUsed = fid == LS_FID_USED_WEIGHT || fid == LS_FID_REMAINING_WEIGHT;
    if (isUsed) beforeV = before.used_weight;
    else if (fid == LS_FID_INITIAL_WEIGHT) beforeV = before.initial_weight;
    else if (fid == LS_FID_SPOOL_WEIGHT) beforeV = before.spool_weight;
    if (len == 4 && (isUsed || fid == LS_FID_INITIAL_WEIGHT || fid == LS_FID_SPOOL_WEIGHT))
      memcpy(&afterV, p + pos, 4);
    LsHistoryEvent e = {};
    e.seq = view.seq;
    e.time = nowt > 1000000000 ? (uint32_t)nowt : 0;
    memcpy(e.ss_key, before.ss_key, LS_KEY_CHARS);
    e.ss_key[LS_KEY_CHARS] = '\0';
    e.source = s_cur_source;
    e.kind = isUsed ? LS_HIST_WEIGH : LS_HIST_CHANGE;
    e.field_id = fid;
    e.before = beforeV;
    e.after = afterV;
    histQueue(e);
    pos += len;
  }
}
static int commitRaw(void* ctx, const uint8_t* entry, size_t len) {
  (void)ctx;
  if (!s_dev) return LS_ERR_BAD_ARG;
  if (s_test_fail_journal) { logSD("LS E LS-05 buffer full"); return LS_ERR_FULL; }
  LsEntryView view;
  size_t consumed = 0;
  if (lsEntryDecode(entry, len, view, &consumed) == LS_OK && view.type == LS_ENTRY_FIELDS)
    histNoteSpoolPatch(view);
  LsStatus st = lsStorageJournalAppend(s_dev, entry, len);
  if (st == LS_OK) st = lsStoreApplyEntry(s_dev->store, entry, len);
  return (int)st;
}
static void histDrain() {
  if (!s_inited || !s_dev) return;
  while (s_hist_count > 0) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    LsHistoryEvent ev = s_hist_q[s_hist_head];
    bool ok = lsStorageHistoryAppend(s_dev, ev);
    if (!ok) { (void)lsStorageHistoryRollover(s_dev); ok = lsStorageHistoryAppend(s_dev, ev); }
    if (ok) { s_hist_head = (uint8_t)((s_hist_head + 1) % HIST_Q_MAX); s_hist_count--; }
    xSemaphoreGive(s_lock);
    if (!ok) { logSD("History: append failed, file full"); break; }
  }
}
static bool localArchiveReadSync(uint32_t slot, LsSpoolRec* sp, LsFilamentRec* fil, LsVendorRec* ven) {
  if (!s_arch_mtx || !s_arch_done) return false;
  if (xSemaphoreTake(s_arch_mtx, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
  (void)xSemaphoreTake(s_arch_done, 0);
  s_arch_op = 4;
  s_arch_id = slot;
  s_arch_rd_sp = sp;
  s_arch_rd_fil = fil;
  s_arch_rd_ven = ven;
  s_arch_status = 500;
  s_arch_req = true;
  const bool got = xSemaphoreTake(s_arch_done, pdMS_TO_TICKS(5000)) == pdTRUE;
  if (!got) s_arch_req = false;
  const bool ok = got && s_arch_status == 200;
  xSemaphoreGive(s_arch_mtx);
  return ok;
}

int localStorageArchiveFindTag(void* ctx, const char* uid) {
  (void)ctx;
  return (s_dev && s_dev->archive && s_dev->store) ? lsArchiveFindByTag(s_dev->store, s_dev->archive, uid) : -1;
}
int localStorageArchiveFindId(void* ctx, uint32_t id) {
  (void)ctx;
  return (s_dev && s_dev->archive) ? lsArchiveFindByNumber(s_dev->archive, id) : -1;
}
bool localStorageArchiveReadCb(void* ctx, uint32_t slot, LsSpoolRec* sp, LsFilamentRec* fil, LsVendorRec* ven) {
  (void)ctx;
  if (onLoopTask()) {
    return s_dev && lsStorageArchiveRead(s_dev, slot, *sp, *fil, *ven) == LS_OK;
  }
  // Never wait for the loop while holding s_lock (K4a): the loop needs this
  // lock in its own tick and in web handlers before it can serve the request.
  if (s_lock) xSemaphoreGive(s_lock);
  const bool ok = localArchiveReadSync(slot, sp, fil, ven);
  if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY);
  return ok;
}

static bool archRequestSync(uint32_t id, uint8_t op, char* out, size_t n, int* status) {
  if (!s_arch_mtx || !s_arch_done) return false;
  if (xSemaphoreTake(s_arch_mtx, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
  (void)xSemaphoreTake(s_arch_done, 0);
  s_arch_id = id;
  s_arch_op = op;
  s_arch_out = out;
  s_arch_out_size = n;
  s_arch_status = 500;
  s_arch_req = true;
  const bool got = xSemaphoreTake(s_arch_done, pdMS_TO_TICKS(5000)) == pdTRUE;
  if (!got) s_arch_req = false;
  *status = got ? s_arch_status : 503;
  xSemaphoreGive(s_arch_mtx);
  return true;
}

// Web handlers run in the loop task: an archive operation must run here
// directly (the synchronous worker handshake below would wait for the tick
// that is this very call and deadlock).
static bool archiveOpSync(uint32_t id, uint8_t op, char* out, size_t n, int* status) {
  if (onLoopTask()) {
    histDrain();  // keep history in seq order before a direct archive event
    localInventoryLock();
    *status = lsArchiveOp(s_dev, id, op, out, n);
    localInventoryUnlock();
    return true;
  }
  return archRequestSync(id, op, out, n, status);
}

bool localStorageHandle(const LsSpoolmanReq& req, char* out, size_t out_size, int* status) {
  if (!status) return false;
  if (!s_inited) {
    const char* code = "LS-14";
    const char* msg = "storage not ready";
    if (s_last_boot == LS_ERR_NO_CARD) { code = "LS-02"; msg = "card missing"; }
    else if (s_last_boot == LS_ERR_CARD_BAD) { code = "LS-03"; msg = "card not readable"; }
    else if (s_last_boot == LS_ERR_NO_STAND) { code = "LS-06"; msg = "no valid stand"; }
    else if (s_last_boot == LS_ERR_FOREIGN) { code = "LS-08"; msg = "foreign journal"; }
    else if (s_last_boot == LS_ERR_FORMAT_NEWER) { code = "LS-12"; msg = "firmware too old"; }
    else if (s_last_boot == LS_ERR_FORMAT_OLD) { code = "LS-12"; msg = "older format"; }
    snprintf(out, out_size, "{\"message\":\"%s\",\"code\":\"%s\"}", msg, code);
    *status = 503;
    return true;
  }
  if (!s_dev || !s_lock) return false;
  // Loading guard first: archive operations may never touch a half loaded store.
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const bool loading = s_dev->loading;
  const bool importing = s_dev->import_store != nullptr || s_dev->wr_import != 0;
  xSemaphoreGive(s_lock);
  if (loading || importing) {
    snprintf(out, out_size, "{\"message\":\"%s\",\"code\":\"LS-20\"}",
             loading ? "loading" : "importing");
    *status = 503; return true;
  }
  s_web_seen = true;
  if (req.method && req.path && !strncmp(req.path, "/api/v1/tag/scan", 17)) {
    // A scan burst pauses a running stand step (task 2 b): the scan answers
    // from the PSRAM index and never waits for the card write.
    s_scan_pause_until_ms = (uint32_t)millis() + LS_SCAN_PAUSE_MS;
  }
  if (req.method && req.path) {
    const bool single = !strncmp(req.path, "/api/v1/spool/", 14) && !strchr(req.path + 14, '/');
    if (single && strcmp(req.method, "PATCH") == 0) {
      if (req.body_len >= LS_HTTP_PATCH_MAX) {
        snprintf(out, out_size, "{\"message\":\"body too large\",\"code\":\"\"}");
        *status = 413; return true;  // W7: before any change
      }
      static const char* const PATCH_FIELDS[] = {
          "rev_seq", "remaining_weight", "used_weight", "initial_weight", "spool_weight",
          "archived", "location", "lot_nr", "last_used", "first_used", "price",
          "comment", "extra" };
      char bad[32];
      if (lsBodyUnknownField(req.body, req.body_len, PATCH_FIELDS,
                             sizeof(PATCH_FIELDS) / sizeof(PATCH_FIELDS[0]), bad)) {
        snprintf(out, out_size, "{\"message\":\"unknown field\",\"code\":\"\"}");
        *status = 400; return true;  // W6: never drop fields silently
      }
      bool want = false;
      if (lsBodyArchived(req.body, req.body_len, &want)) {
        const uint32_t id = (uint32_t)atol(req.path + 14);
        if (!id) { *status = 400; return true; }
        const int conflict = localArchiveConflict(id, req.body, req.body_len, out, out_size);
        if (conflict) { *status = conflict; return true; }
        if (lsBodyHasOtherFields(req.body, req.body_len)) {
          if (!s_patch_buf) { *status = 503; return true; }
          char* stripped = s_patch_buf;
          char* noRev = s_patch_buf + LS_HTTP_PATCH_MAX;
          lsStripArchived(req.body, req.body_len, stripped, LS_HTTP_PATCH_MAX);
          LsSpoolmanReq r2 = req;
          r2.body = (const uint8_t*)stripped;
          r2.body_len = strlen(stripped);
          if (want) {
            const int pre = localArchivePreflight(id, out, out_size);
            if (pre) { *status = pre; return true; }
            if (!localStorageHandle(r2, out, out_size, status) || *status < 200 || *status >= 300) return true;
            histDrain();
            return archiveOpSync(id, 1, out, out_size, status);
          }
          if (!archiveOpSync(id, 2, out, out_size, status) || *status < 200 || *status >= 300) return true;
          const size_t nlen = lsStripRevSeq(r2.body, r2.body_len, noRev, LS_HTTP_PATCH_MAX);
          if (nlen) { r2.body = (const uint8_t*)noRev; r2.body_len = nlen; }
          return localStorageHandle(r2, out, out_size, status);
        }
        if (archiveOpSync(id, want ? 1 : 2, out, out_size, status)) return true;
      }
    }
    if (single && strcmp(req.method, "DELETE") == 0) {
      const uint32_t id = (uint32_t)atol(req.path + 14);
      bool active = false;
      xSemaphoreTake(s_lock, portMAX_DELAY);
      active = lsStoreFindSpoolById(s_dev->store, id) >= 0;
      xSemaphoreGive(s_lock);
      if (!active && id && archiveOpSync(id, 3, out, out_size, status)) return true;
    }
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  s_store_readers++;
  LsCatalogIo cio = { nullptr, nullptr, 0 };
  (void)localStorageCatalogIo(&cio);
  char base[96];
  (void)localInventoryBaseUrl(base, sizeof(base));
  const bool is_measure = req.path && strstr(req.path, "/measure") != nullptr;
  const uint8_t prev_source = s_cur_source;
  s_cur_source = is_measure ? LS_SOURCE_TAG : LS_SOURCE_WEB;
  LsSpoolmanCtx ctx = { s_dev->store, s_dev->archive, commitRaw, nullptr, cio,
                        base[0] ? base : nullptr, localStorageArchiveFindTag, localStorageArchiveFindId,
                        localStorageArchiveReadCb, nullptr, localInventoryColdLoad, localInventoryColdSave,
                        localInventoryCommentGet, localInventoryCommentSet, localInventoryArchiveCommentGet };
  const int code = lsSpoolmanHandle(ctx, req, out, out_size);
  s_cur_source = prev_source;
  if (code >= 400) {
    char ec[6];
    lsSpoolmanLastError(ctx, ec);
    if (ec[0]) noteErr(ec);
  }
  if (s_store_readers) s_store_readers--;
  xSemaphoreGive(s_lock);
  *status = code;
  return true;
}
void localStorageLockRaw() { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
void localStorageUnlockRaw() { if (s_lock) xSemaphoreGive(s_lock); }
bool localStorageAcquireReader(LsStore** store, LsArchiveIndex** archive) {
  if (!localStorageReady() || !s_dev || !s_lock) return false;
  localStorageLockRaw();
  if (!s_dev->store || s_dev->loading || s_dev->import_store || s_dev->wr_import) {
    localStorageUnlockRaw();
    return false;
  }
  *store = s_dev->store;
  *archive = s_dev->archive;
  s_store_readers++;
  localStorageUnlockRaw();
  return true;
}
void localStorageReleaseReader() {
  if (!s_lock) return;
  localStorageLockRaw();
  if (s_store_readers) s_store_readers--;
  localStorageUnlockRaw();
}
void localInventoryLock() { s_web_seen = true; if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
void localInventoryUnlock() { if (s_lock) xSemaphoreGive(s_lock); }
LsStore* localInventoryStore() { return (s_inited && s_dev) ? s_dev->store : nullptr; }
LsStorage* localInventoryDev() { return s_inited ? s_dev : nullptr; }
LsArchiveIndex* localInventoryArchive() { return (s_inited && s_dev) ? s_dev->archive : nullptr; }
LocalStatusInfo localInventoryStatus() {
  LocalStatusInfo info = {};
  info.card = sd_available;
  if (!s_inited || !s_dev || !s_lock) return info;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  info.ready = true;
  info.loading = s_dev->loading != 0;
  info.dirty = s_dev->store && s_dev->store->seq > s_dev->last_stand_seq;
  info.card_failed = s_dev->card_failed != 0;
  info.seq = s_dev->store ? s_dev->store->seq : 0;
  info.last_stand_seq = s_dev->last_stand_seq;
  for (int i = 0; i < 2; i++) {
    info.slot_valid[i] = s_dev->slot_valid[i] != 0;
    info.slot_seq[i] = s_dev->slot_seq[i];
  }
  const uint32_t used = s_dev->j.write_sector * LS_FLASH_SECTOR_BYTES + s_dev->j.write_off;
  const uint32_t cap = LS_FLASH_SECTORS * LS_FLASH_SECTOR_BYTES;
  info.buffer_pct = cap ? (uint8_t)((used * 100u) / cap) : 0;
  info.hist_used = s_dev->hist_used;
  info.archive_count = s_dev->archive ? s_dev->archive->count : 0;
  info.error_count = 0;
  for (uint8_t k = 0; k < s_err_count && k < 5; k++) {
    const uint8_t idx = (uint8_t)((s_err_head + 5u - 1u - k) % 5u);
    memcpy(info.errors[k], s_err_ring[idx].code, 5);
    info.error_times[k] = s_err_ring[idx].at;
    info.error_count++;
  }
  xSemaphoreGive(s_lock);
  return info;
}
size_t localStorageTestJson(char* out, size_t n) {
  if (!out || n == 0) return 0;
  if (!s_inited || !s_dev || !s_lock) {
    return (size_t)snprintf(out, n, "{\"inited\":false,\"pending\":%u,\"boot\":%d}",
                            (unsigned)s_pending, s_last_boot);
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
  int32_t active = -1;
  uint32_t hist = 0;
  if (s_inited && s_dev) {
    active = 0;
    for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
      LsSpoolRec sp;
      if (lsStoreGetSpool(s_dev->store, (int)i, sp) == LS_OK && !sp.archived) active++;
    }
    hist = s_dev->hist_used;
  }
  return (size_t)snprintf(out, n,
    "{\"inited\":true,\"loading\":%s,\"writing\":%s,\"msg\":\"%s\",\"boot\":%d,"
    "\"phase\":%d,\"seq\":%u,\"stand_seq\":%u,\"dirty\":%s,\"card_failed\":%d,"
    "\"active\":%d,\"archive\":%u,\"hist_used\":%u,\"uptime_ms\":%u,\"heap_free\":%u,"
    "\"heap_min\":%u,\"psram_free\":%u,\"psram_size\":%u,\"importing\":%s}",
    loading ? "true" : "false", writing ? "true" : "false",
    writing ? "schreibe Stand" : "", boot, phase, (unsigned)seq, (unsigned)stand,
    dirty ? "true" : "false", failed, (int)active,
    (unsigned)(s_dev->archive ? s_dev->archive->count : 0), (unsigned)hist,
    (unsigned)millis(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
    (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
    (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
    (s_dev && s_dev->import_store) ? "true" : "false");
}
