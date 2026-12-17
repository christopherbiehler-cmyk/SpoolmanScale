#include "hardware/local_storage_hw.h"
#include <Arduino.h>
#include <SD.h>
#include <WiFi.h>
#include <errno.h>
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
#define LS_CAT_UP_BUF_BYTES 4096u
static int s_cat_slot = -1;
static bool s_cat_damaged = false;
static volatile bool s_test_fail_write = false, s_test_fail_journal = false;
static bool s_logged_card_fail = false;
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
static LsCatalogHdr s_cat_hdr = {};
static bool s_cat_scanned = false;
static volatile bool s_cat_req = false;
static uint32_t s_cat_req_off = 0, s_cat_req_len = 0;
static uint8_t* s_cat_req_dst = nullptr;
static volatile uint32_t s_cat_req_res = 0;
static SemaphoreHandle_t s_cat_done = nullptr;
struct LocalErrEv { char code[5]; uint32_t at; };
static LocalErrEv s_err_ring[5];
static uint8_t s_err_head = 0;
static uint8_t s_err_count = 0;
static void noteErr(const char* code) {
  if (!code || !code[0]) return;
  LocalErrEv& e = s_err_ring[s_err_head]; snprintf(e.code, sizeof(e.code), "%s", code); const time_t t = time(nullptr); e.at = t > 1000000000 ? (uint32_t)t : 0; s_err_head = (uint8_t)((s_err_head + 1u) % 5u); if (s_err_count < 5) s_err_count++;
}
static SemaphoreHandle_t s_cat_req_mtx = nullptr;
static bool s_cat_up_active = false;
static bool s_cat_up_hdr_ok = false;
static bool s_cat_up_failed = false;
static uint8_t s_cat_up_slot = 0;
static uint8_t s_cat_up_hdr[LS_CATALOG_HEADER_BYTES];
static LsCatalogHdr s_cat_up_h = {};
static uint32_t s_cat_up_recv = 0;
static uint32_t s_cat_up_crc = 0;
static uint32_t s_cat_up_crc2 = 0;
static uint32_t s_cat_up_fpos = 0;
static uint32_t s_cat_up_woff = 0;
static uint32_t s_cat_up_buflen = 0;
static uint8_t* s_cat_up_buf = nullptr;
static bool hwFlashRead(void* ctx, uint32_t off, uint8_t* buf, uint32_t len) {
  (void)ctx; if (!s_part || off > DATA_LOCAL_BUFFER_BYTES || len > DATA_LOCAL_BUFFER_BYTES - off) return false; return esp_partition_read(s_part, DATA_LOCAL_BUFFER_OFFSET + off, buf, len) == ESP_OK;
}
static bool hwFlashWrite(void* ctx, uint32_t off, const uint8_t* buf, uint32_t len) {
  (void)ctx; if (!s_part || off > DATA_LOCAL_BUFFER_BYTES || len > DATA_LOCAL_BUFFER_BYTES - off) return false; return esp_partition_write(s_part, DATA_LOCAL_BUFFER_OFFSET + off, buf, len) == ESP_OK;
}
static bool hwFlashErase(void* ctx, uint32_t sector) {
  (void)ctx; if (!s_part || sector >= LS_FLASH_SECTORS) return false;
  return esp_partition_erase_range(s_part, DATA_LOCAL_BUFFER_OFFSET + sector * LS_FLASH_SECTOR_BYTES,
                                   LS_FLASH_SECTOR_BYTES) == ESP_OK;
}
static bool hwDirEnsure(void* ctx, const char* path) {
  (void)ctx; if (SD.exists(path)) return true; return SD.mkdir(path);
}
static bool hwFileExists(void* ctx, const char* path) {
  (void)ctx; return SD.exists(path);
}
static File s_cache;
static char s_cache_path[64];
static bool s_cache_open = false;
static File* hwFile(const char* path) {
  if (s_cache_open && strcmp(s_cache_path, path) == 0) return &s_cache;
  if (s_cache_open) { s_cache.close(); s_cache_open = false; }
  s_cache = SD.open(path, "r+"); if (!s_cache) return nullptr; snprintf(s_cache_path, sizeof(s_cache_path), "%s", path); s_cache_open = true; return &s_cache;
}
static void hwFileClose() { if (s_cache_open) { s_cache.close(); s_cache_open = false; } }
static bool hwFileCreate(void* ctx, const char* path, uint32_t size) {
  (void)ctx; if (SD.exists(path)) return false; if (!s_dev) return false; if (s_cache_open && strcmp(s_cache_path, path) == 0) hwFileClose(); File f = SD.open(path, FILE_WRITE); if (!f) return false; memset(s_dev->load_buf, 0, LS_STATE_PIECE_BYTES); uint32_t left = size; bool ok = true;
  while (left > 0) {
    const uint32_t n = left > LS_STATE_PIECE_BYTES ? LS_STATE_PIECE_BYTES : left;
    if (f.write(s_dev->load_buf, n) != n) { ok = false; break; }
    left -= n;
  }
  f.close(); return ok;
}
static bool hwFileSize(void* ctx, const char* path, uint32_t* out) {
  (void)ctx; File* f = hwFile(path); if (!f) return false; if (out) *out = (uint32_t)f->size(); return true;
}
static bool hwFileRead(void* ctx, const char* path, uint32_t off, uint8_t* buf, uint32_t len) {
  (void)ctx; File* f = hwFile(path); if (!f) return false; return f->seek(off) && f->read(buf, len) == (int)len;
}
static bool hwFileWrite(void* ctx, const char* path, uint32_t off, const uint8_t* buf, uint32_t len) {
  (void)ctx; if (s_test_fail_write) return false; File* f = hwFile(path); if (!f) return false; return f->seek(off) && f->write(buf, len) == (int)len;
}
static bool initIo() {
  s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, NULL); if (!s_part) return false; if (s_part->size < DATA_LOCAL_BUFFER_OFFSET + DATA_LOCAL_BUFFER_BYTES) return false; memset(&s_io, 0, sizeof(s_io)); s_io.flash_read = hwFlashRead; s_io.flash_write = hwFlashWrite; s_io.flash_erase = hwFlashErase;
  s_io.dir_ensure = hwDirEnsure; s_io.file_exists = hwFileExists; s_io.file_create = hwFileCreate; s_io.file_size = hwFileSize; s_io.file_read = hwFileRead; s_io.file_write = hwFileWrite; s_io.card_present = sd_available;
  return true;
}
static bool allocStorage() {
  if (s_store) return true;
  s_lock = xSemaphoreCreateMutex(); if (!s_lock) return false; s_cat_done = xSemaphoreCreateBinary();
  s_cat_req_mtx = xSemaphoreCreateMutex(); if (!s_cat_done || !s_cat_req_mtx) return false;
  s_arch_done = xSemaphoreCreateBinary(); s_arch_mtx = xSemaphoreCreateMutex();
  if (!s_arch_done || !s_arch_mtx) return false;
  s_store = (LsStore*)heap_caps_malloc(sizeof(LsStore), MALLOC_CAP_SPIRAM); s_arch = (LsArchiveIndex*)heap_caps_malloc(sizeof(LsArchiveIndex), MALLOC_CAP_SPIRAM);
  s_dev = (LsStorage*)heap_caps_malloc(sizeof(LsStorage), MALLOC_CAP_SPIRAM); if (!s_store || !s_arch || !s_dev) return false;
  memset(s_store, 0, sizeof(LsStore)); memset(s_arch, 0, sizeof(LsArchiveIndex));
  memset(s_dev, 0, sizeof(LsStorage)); return true;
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
static uint32_t readCardCount() {
  uint8_t buf[LS_INFO_FILE_BYTES];
  if (!s_io.file_exists(s_io.ctx, LS_PATH_INFO)) return 0;
  if (!s_io.file_read(s_io.ctx, LS_PATH_INFO, 0, buf, sizeof(buf))) return 0;
  buf[sizeof(buf) - 1] = '\0';
  const char* p = strstr((const char*)buf, "\"spools\":");
  if (!p) return 0;
  return (uint32_t)strtoul(p + 9, nullptr, 10);
}
static const char* catalogPath(int slot) {
  return slot == 0 ? LS_PATH_CATALOG_A : LS_PATH_CATALOG_B;
}
void localCatalogRefresh() {
  s_cat_slot = -1;
  s_cat_damaged = false;
  memset(&s_cat_hdr, 0, sizeof(s_cat_hdr));
  if (!s_io.file_read) return;
  bool any = false;
  for (int i = 0; i < 2; i++) {
    if (s_io.file_exists && s_io.file_exists(s_io.ctx, catalogPath(i))) any = true;
  }
  for (int i = 0; i < 2; i++) {
    uint8_t hdr[LS_CATALOG_HEADER_BYTES];
    if (!s_io.file_read(s_io.ctx, catalogPath(i), 0, hdr, sizeof(hdr))) continue;
    LsCatalogHdr h;
    if (!lsCatalogParseHeader(hdr, &h)) continue;
    if (s_cat_slot < 0 || h.build_time > s_cat_hdr.build_time) {
      s_cat_slot = i;
      s_cat_hdr = h;
    }
  }
  if (s_cat_slot < 0 && any) s_cat_damaged = true;
}
LocalCatalogInfo localCatalogInfo() {
  LocalCatalogInfo info = {};
  if (s_cat_slot < 0) return info;
  info.present = true;
  info.entries = s_cat_hdr.entry_count;
  info.pairs = s_cat_hdr.pair_count;
  info.build_time = s_cat_hdr.build_time;
  info.payload_crc = s_cat_hdr.payload_crc;
  return info;
}
static void catalogFlushUpload() {
  if (!s_cat_up_buflen || s_cat_up_failed) return;
  if (!s_io.file_write(s_io.ctx, catalogPath(s_cat_up_slot), s_cat_up_woff,
                       s_cat_up_buf, s_cat_up_buflen))
    s_cat_up_failed = true;
  s_cat_up_woff += s_cat_up_buflen;
  s_cat_up_buflen = 0;
}
bool localCatalogUploadBegin(uint32_t total_len) {
  (void)total_len;
  if (!s_inited || !s_io.file_write) return false;
  if (!s_cat_up_buf)
    s_cat_up_buf = (uint8_t*)heap_caps_malloc(LS_CAT_UP_BUF_BYTES, MALLOC_CAP_SPIRAM);
  if (!s_cat_up_buf) return false;
  s_cat_up_active = true;
  s_cat_up_hdr_ok = false;
  s_cat_up_failed = false;
  s_cat_up_recv = 0;
  s_cat_up_fpos = 0;
  s_cat_up_woff = 0;
  s_cat_up_buflen = 0;
  s_cat_up_crc = lsCrc32Begin();
  s_cat_up_slot = (s_cat_slot == 0) ? 1 : 0;
  return true;
}
static bool catalogUploadHeader() {
  LsCatalogHdr h;
  if (!lsCatalogParseHeader(s_cat_up_hdr, &h)) return false;
  if (h.data_bytes > (uint32_t)LS_CATALOG_FILE_BYTES) return false;
  s_cat_up_h = h;
  return true;
}
static void catalogUploadData(const uint8_t* data, uint32_t len) {
  while (len > 0 && s_cat_up_active && !s_cat_up_failed) {
    if (!s_cat_up_hdr_ok) {
      uint32_t take = LS_CATALOG_HEADER_BYTES - s_cat_up_recv;
      if (take > len) take = len;
      memcpy(s_cat_up_hdr + s_cat_up_recv, data, take);
      s_cat_up_recv += take;
      data += take;
      len -= take;
      if (s_cat_up_recv == LS_CATALOG_HEADER_BYTES) {
        s_cat_up_hdr_ok = catalogUploadHeader();
        if (!s_cat_up_hdr_ok) { s_cat_up_failed = true; return; }
        s_cat_up_fpos = LS_CATALOG_HEADER_BYTES;
      }
      continue;
    }
    if (s_cat_up_fpos >= s_cat_up_h.data_bytes) { s_cat_up_recv += len; break; }
    uint32_t take = len;
    if (take > s_cat_up_h.data_bytes - s_cat_up_fpos) take = s_cat_up_h.data_bytes - s_cat_up_fpos;
    s_cat_up_crc = lsCrc32Add(s_cat_up_crc, data, take);
    uint32_t done = 0;
    while (done < take) {
      if (s_cat_up_buflen == 0) s_cat_up_woff = s_cat_up_fpos + done;
      uint32_t room = LS_CAT_UP_BUF_BYTES - s_cat_up_buflen;
      uint32_t n = take - done;
      if (n > room) n = room;
      memcpy(s_cat_up_buf + s_cat_up_buflen, data + done, n);
      s_cat_up_buflen += n;
      done += n;
      if (s_cat_up_buflen == LS_CAT_UP_BUF_BYTES) catalogFlushUpload();
    }
    s_cat_up_fpos += take;
    s_cat_up_recv += take;
    data += take;
    len -= take;
  }
}
bool localCatalogUploadChunk(const uint8_t* data, uint32_t len) {
  if (!s_cat_up_active) return false;
  catalogUploadData(data, len);
  return !s_cat_up_failed;
}
bool localCatalogUploadEnd(bool aborted) {
  if (!s_cat_up_active) return false;
  catalogFlushUpload();
  s_cat_up_active = false;
  s_cat_up_crc2 = lsCrc32End(s_cat_up_crc);
  bool ok = !aborted && !s_cat_up_failed && s_cat_up_hdr_ok &&
            s_cat_up_fpos >= s_cat_up_h.data_bytes &&
            s_cat_up_woff == s_cat_up_h.data_bytes &&
            s_cat_up_crc2 == s_cat_up_h.payload_crc;
  if (ok) {
    ok = s_io.file_write(s_io.ctx, catalogPath(s_cat_up_slot), 0,
                         s_cat_up_hdr, LS_CATALOG_HEADER_BYTES);
    if (ok) {
      s_cat_slot = s_cat_up_slot;
      s_cat_hdr = s_cat_up_h;
      logSDf("Catalog: slot %u, %u entries, %u pairs, crc %08x",
             (unsigned)s_cat_slot, (unsigned)s_cat_hdr.entry_count,
             (unsigned)s_cat_hdr.pair_count, (unsigned)s_cat_hdr.payload_crc);
    }
  }
  if (!ok) logSD("Catalog: upload rejected, previous catalog stays");
  return ok;
}
static bool catHwRead(void* ctx, uint32_t off, uint8_t* buf, uint32_t len) {
  (void)ctx;
  return localCatalogReadSync(off, buf, len);
}
bool localCatalogReadSync(uint32_t off, uint8_t* buf, uint32_t len) {
  if (!s_cat_req_mtx || !s_cat_done || s_cat_slot < 0) return false;
  if (xSemaphoreTake(s_cat_req_mtx, portMAX_DELAY) != pdTRUE) return false;
  (void)xSemaphoreTake(s_cat_done, 0);   // drop a stale give
  s_cat_req_off = off;
  s_cat_req_len = len;
  s_cat_req_dst = buf;
  s_cat_req_res = 0;
  s_cat_req = true;
  (void)xSemaphoreTake(s_cat_done, portMAX_DELAY);
  const bool ok = (s_cat_req_res == len);
  xSemaphoreGive(s_cat_req_mtx);
  return ok;
}
static uint8_t* s_exp_buf = nullptr;
static uint32_t s_export_tried_ms = 0;
static uint32_t s_stand_seen_seq = 0;
static LsStore* s_import_old = nullptr;
#define HIST_Q_MAX 8u
static LsHistoryEvent s_hist_q[HIST_Q_MAX];
static uint8_t s_hist_head = 0;
static uint8_t s_hist_count = 0;
static uint8_t s_cur_source = LS_SOURCE_WEB;
static void histDrain();
static bool s_load_was = false;
struct ExpFileSink {
  File* f;
  uint32_t written;
  bool ok;
};
static bool expFileSink(void* ctx, const char* data, size_t len) {
  ExpFileSink* s = (ExpFileSink*)ctx;
  if (!s->ok || !s->f) return false;
  if (s->written + len > (uint32_t)LS_EXPORT_SLOT_BYTES) { s->ok = false; return false; }
  if (s->f->write((const uint8_t*)data, len) != len) { s->ok = false; return false; }
  s->written += (uint32_t)len;
  return true;
}
static bool exportSlotNow() {
  if (!s_inited || !s_dev || !s_lock) return false;
  if (!s_exp_buf) s_exp_buf = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (!s_exp_buf) return false;
  const uint8_t last = prefsGetUChar("ls_export_slot", 0);
  const uint32_t slot = (last >= 1 && last < LS_EXPORT_SLOTS) ? last + 1u : 1u;
  char path[64];
  lsPathExportSlot(slot, path, sizeof(path));
  File f = SD.open(path, "r+");
  if (!f) { logSDf("Export: slot %u could not be opened", (unsigned)slot); return false; }
  ExpFileSink sink = { &f, 0, true };
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const LsStore* st = s_dev->store;
  const uint32_t seq = st ? st->seq : 0;
  const time_t nowt = time(nullptr);
  const uint32_t stamp = nowt > 1000000000 ? (uint32_t)nowt : 0;
  LsExportOut eo = { stamp, (char*)s_exp_buf, 4096, expFileSink, &sink, localExportHistory, nullptr, lsArchiveExportJson, s_dev };
  const bool ok = st && lsExportWrite(st, eo);
  xSemaphoreGive(s_lock);
  memset(s_exp_buf, ' ', 4096);
  while (sink.ok && sink.written < (uint32_t)LS_EXPORT_SLOT_BYTES) {
    uint32_t n = (uint32_t)LS_EXPORT_SLOT_BYTES - sink.written;
    if (n > 4096) n = 4096;
    if (f.write(s_exp_buf, n) != n) { sink.ok = false; break; }
    sink.written += n;
  }
  f.close();
  if (!ok || !sink.ok) { logSDf("Export: slot %u failed after %u bytes", (unsigned)slot, (unsigned)sink.written); return false; }
  prefsPutUChar("ls_export_slot", (uint8_t)slot);
  prefsPutUInt("ls_export_seq", seq);
  if (stamp) prefsPutUInt("ls_export_time", stamp);
  logSDf("Export: slot %u, %u bytes, seq %u", (unsigned)slot, (unsigned)sink.written, (unsigned)seq);
  return true;
}
static void maybeDailyExport(bool calm) {
  if (!calm || !s_inited || !s_dev || !s_lock) return;
  if ((uint32_t)(millis() - s_export_tried_ms) < 60000u && s_export_tried_ms != 0) return;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const uint32_t seq = s_dev->store ? s_dev->store->seq : 0;
  const bool busy = s_dev->loading || s_dev->wr_phase != LS_WR_IDLE || s_dev->import_store != nullptr;
  xSemaphoreGive(s_lock);
  if (busy) return;
  const uint32_t last_seq = prefsGetUInt("ls_export_seq", 0);
  if (seq <= last_seq) return;
  const uint8_t last_slot = prefsGetUChar("ls_export_slot", 0);
  bool due = last_slot == 0;
  if (!due) {
    const time_t nowt = time(nullptr);
    const uint32_t last_time = prefsGetUInt("ls_export_time", 0);
    if (nowt > 1000000000 && last_time > 0)
      due = ((uint32_t)nowt - last_time) >= 86400u;
    else
      due = millis() >= 86400000u;   // 24 h runtime without NTP
  }
  if (!due) return;
  s_export_tried_ms = millis() ? millis() : 1;
  if (!exportSlotNow()) s_export_tried_ms = millis() ? millis() : 1;
}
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
bool localStorageTestCorruptCatalog() {
  if (!s_inited || !s_io.file_write || !s_io.file_exists) return false;
  const int slot = s_cat_slot >= 0 ? s_cat_slot : 0;
  if (!s_io.file_exists(s_io.ctx, catalogPath(slot))) return false;
  uint8_t bad[8] = { 0 };
  if (!s_io.file_write(s_io.ctx, catalogPath(slot), 0, bad, sizeof(bad))) return false;
  localCatalogRefresh();
  logSD("Catalog: header corrupted by test route");
  return true;
}
LsStatus localInventoryImportJson(const char* json, size_t len, char* err, size_t err_size) {
  if (err && err_size) err[0] = '\0';
  if (!s_inited || !s_dev || !s_lock) return LS_ERR_BAD_ARG;
  localInventoryLock();
  if (s_dev->loading || s_dev->wr_phase != LS_WR_IDLE || s_dev->import_store ||
      s_dev->card_failed) {
    localInventoryUnlock();
    if (err && err_size) snprintf(err, err_size, "busy");
    return LS_ERR_BUSY;
  }
  LsStore* ns = nullptr;
  LsImportIn in = { json, len, s_dev, err, err_size };
  const LsStatus st = localImportFromJson(in, &ns);
  if (st == LS_OK && !lsStorageImportBegin(s_dev, ns)) {
    heap_caps_free(ns);
    localInventoryUnlock();
    if (err && err_size) snprintf(err, err_size, "busy");
    return LS_ERR_BUSY;
  }
  if (st == LS_OK) {
    s_import_old = s_dev->store;
    logSD("Import: validated, writing new stand");
  }
  localInventoryUnlock();
  return st;
}
void localInventoryPrepareOta() {
  if (!s_inited || !s_dev || !s_lock) return;
  (void)exportSlotNow();
  xSemaphoreTake(s_lock, portMAX_DELAY);
  if (s_dev) s_dev->force_write = 1;
  xSemaphoreGive(s_lock);
  const uint32_t start = millis();
  for (int i = 0; i < 4000 && s_inited && s_dev && millis() - start < 15000; i++) {
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool done = !s_dev->loading && s_dev->wr_phase == LS_WR_IDLE &&
                      s_dev->store && s_dev->store->seq <= s_dev->last_stand_seq;
    if (!done) lsStorageStep(s_dev, true, (uint32_t)millis());
    xSemaphoreGive(s_lock);
    if (done) break;
    delay(1);
  }
  logSD("Local inventory: fresh stand and export slot before OTA");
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
  s_cat_scanned = false;
  if (st == LS_ERR_NO_CARD) logSD("LS E LS-02 card missing at start");
  else if (st == LS_ERR_CARD_BAD) logSD("LS E LS-03 card not readable");
  else if (st == LS_ERR_NO_STAND) logSD("LS E LS-06 no valid stand");
  else if (st == LS_ERR_FORMAT_NEWER) logSD("LS E LS-12 firmware too old");
  return mapBootStatus(st);
}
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
  s_cat_scanned = false;
  prefsPutString(LS_NVS_INV_ID, s_store->inventory_id);
  s_act_state = LS_ACT_DONE;
}
static bool doSetup() {
  if (s_inited && s_dev) return true;
  if (!allocStorage()) return false;
  if (!initIo()) return false;
  if (esp_reset_reason() == ESP_RST_BROWNOUT) { logSD("LS W reset_reason=brownout"); }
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
void localStorageFileClose() { hwFileClose(); }
int localStorageCatalogStatus() {
  if (s_cat_slot >= 0) return 1;
  return s_cat_damaged ? 2 : 0;
}
bool localStorageCatalogIo(LsCatalogIo* out) {
  if (!out) return false;
  out->ctx = nullptr; out->read = nullptr; out->size = 0;
  if (s_cat_slot < 0 && !s_cat_damaged) return false;
  out->read = catHwRead;
  out->size = (uint32_t)LS_CATALOG_FILE_BYTES;
  return true;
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
  if (s_cat_req && s_io.file_read) {
    const uint32_t off = s_cat_req_off, len = s_cat_req_len;
    uint8_t* dst = s_cat_req_dst;
    bool ok = s_cat_slot >= 0 &&
              s_io.file_read(s_io.ctx, catalogPath(s_cat_slot), off, dst, len);
    s_cat_req_res = ok ? len : 0;
    s_cat_req = false;
    xSemaphoreGive(s_cat_done);
  }
  if (s_arch_req) {
    if (s_arch_op == 4) {
      s_arch_status = (s_dev && lsStorageArchiveRead(s_dev, s_arch_id, *s_arch_rd_sp, *s_arch_rd_fil, *s_arch_rd_ven) == LS_OK) ? 200 : 500;
    } else {
      localInventoryLock();
      s_arch_status = lsArchiveOp(s_dev, s_arch_id, s_arch_op, s_arch_out, s_arch_out_size);
      localInventoryUnlock();
    }
    s_arch_req = false;
    xSemaphoreGive(s_arch_done);
  }
  if (s_inited && !s_cat_scanned) {
    s_cat_scanned = true;
    localCatalogRefresh();
  }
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
  if (s_pending == 3) {
    s_pending = 0;
    if (allocStorage() && initIo()) {
      const uint64_t bits = ((uint64_t)esp_random() << 32) | (uint64_t)esp_random();
      const LsStatus st = lsStorageSetup(&s_io, s_store, s_arch, bits, s_dev);
      s_inited = (st == LS_OK);
      s_cat_scanned = false;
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
    calm = !tag_present && !webBrowserSeenWithin(LS_QUIET_MS) && !backendListBusy() &&
           displayQuietFor(LS_QUIET_MS);
  }
  const uint32_t now = (uint32_t)millis();
  xSemaphoreTake(s_lock, portMAX_DELAY);
  lsStorageStep(s_dev, calm, now);
  const bool done = s_dev->wr_phase == LS_WR_IDLE && !s_dev->loading;
  if (s_dev->card_failed && !s_logged_card_fail) {
    s_logged_card_fail = true;
    logSD("LS E LS-04 card writes failed");
  }
  xSemaphoreGive(s_lock);
  if (done && s_test_calm) s_test_calm = false;
  if (done && s_dev && s_dev->last_stand_seq != s_stand_seen_seq &&
      s_dev->store && s_dev->store->seq <= s_dev->last_stand_seq) {
    s_stand_seen_seq = s_dev->last_stand_seq;
    const time_t tnow = time(nullptr);
    if (tnow > 1000000000) prefsPutUInt("ls_stand_ts", (uint32_t)tnow);
  }
  if (s_import_old && s_dev && s_dev->store != s_import_old && s_dev->wr_phase == LS_WR_IDLE) {
    heap_caps_free(s_import_old);
    s_import_old = nullptr;
    logSD("Import: new stand active");
  }
  if (done) maybeDailyExport(calm);
  histDrain();
  if (s_dev && s_dev->loading) s_load_was = true;
  else if (s_load_was && s_dev) {
    s_load_was = false;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    const bool changed = lsArchiveReconcile(s_dev);
    if (changed) { s_dev->force_write = 1; logSD("Archive: duplicate after power cut resolved"); }
    xSemaphoreGive(s_lock);
  }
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
    if (fid == LS_FID_REMAINING_WEIGHT) beforeV = before.remaining_weight;
    else if (fid == LS_FID_INITIAL_WEIGHT) beforeV = before.initial_weight;
    else if (fid == LS_FID_SPOOL_WEIGHT) beforeV = before.spool_weight;
    if (len == 4 && (fid == LS_FID_REMAINING_WEIGHT || fid == LS_FID_INITIAL_WEIGHT || fid == LS_FID_SPOOL_WEIGHT))
      memcpy(&afterV, p + pos, 4);
    LsHistoryEvent e = {};
    e.seq = view.seq;
    e.time = nowt > 1000000000 ? (uint32_t)nowt : 0;
    memcpy(e.ss_key, before.ss_key, LS_KEY_CHARS);
    e.ss_key[LS_KEY_CHARS] = '\0';
    e.source = s_cur_source;
    e.kind = (fid == LS_FID_REMAINING_WEIGHT) ? LS_HIST_WEIGH : LS_HIST_CHANGE;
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
uint32_t localInventoryHistoryUsed() {
  if (!s_inited || !s_dev) return 0;
  const uint32_t per = LS_HISTORY_FILE_BYTES / LS_HISTORY_EVENT_BYTES;
  const uint32_t prev = s_dev->hist_file > 1 ? (s_dev->hist_file - 1) * per : 0;
  return (prev + s_dev->hist_used / LS_HISTORY_EVENT_BYTES) * LS_HISTORY_EVENT_BYTES;
}
bool localInventoryHistoryRead(uint32_t index, LsHistoryEvent* out) {
  if (!out || !s_inited || !s_dev || !s_io.file_read) return false;
  const uint32_t per = LS_HISTORY_FILE_BYTES / LS_HISTORY_EVENT_BYTES;
  const uint32_t file = 1 + index / per;
  const uint32_t slot = index % per;
  if (file > s_dev->hist_file) return false;
  if (file == s_dev->hist_file && slot * LS_HISTORY_EVENT_BYTES >= s_dev->hist_used) return false;
  char pth[64];
  lsPathHistoryFile(file, pth, sizeof(pth));
  uint8_t buf[LS_HISTORY_EVENT_BYTES];
  if (!s_io.file_read(s_io.ctx, pth, slot * LS_HISTORY_EVENT_BYTES, buf, sizeof(buf))) return false;
  return lsHistoryDecode(buf, sizeof(buf), *out) == LS_OK;
}static bool localArchiveReadSync(uint32_t slot, LsSpoolRec* sp, LsFilamentRec* fil, LsVendorRec* ven) {
  if (!s_arch_mtx || !s_arch_done) return false;
  xSemaphoreTake(s_arch_mtx, portMAX_DELAY);
  (void)xSemaphoreTake(s_arch_done, 0);
  s_arch_op = 4; s_arch_id = slot;
  s_arch_rd_sp = sp; s_arch_rd_fil = fil; s_arch_rd_ven = ven;
  s_arch_status = 500; s_arch_req = true;
  (void)xSemaphoreTake(s_arch_done, portMAX_DELAY);
  const bool ok = s_arch_status == 200;
  xSemaphoreGive(s_arch_mtx);
  return ok;
}

static int archFindTag(void* ctx, const char* uid) {
  (void)ctx;
  return (s_dev && s_dev->archive) ? lsArchiveFindByTag(s_dev->archive, uid) : -1;
}
static int archFindId(void* ctx, uint32_t id) {
  (void)ctx;
  return (s_dev && s_dev->archive) ? lsArchiveFindByNumber(s_dev->archive, id) : -1;
}
static bool archReadCb(void* ctx, uint32_t slot, LsSpoolRec* sp, LsFilamentRec* fil, LsVendorRec* ven) {
  (void)ctx;
  return localArchiveReadSync(slot, sp, fil, ven);
}

static bool archRequestSync(uint32_t id, uint8_t op, char* out, size_t n, int* status) {
  if (!s_arch_mtx || !s_arch_done) return false;
  xSemaphoreTake(s_arch_mtx, portMAX_DELAY);
  (void)xSemaphoreTake(s_arch_done, 0);
  s_arch_id = id; s_arch_op = op; s_arch_out = out; s_arch_out_size = n;
  s_arch_status = 500; s_arch_req = true;
  (void)xSemaphoreTake(s_arch_done, portMAX_DELAY);
  *status = s_arch_status;
  xSemaphoreGive(s_arch_mtx);
  return true;
}
bool localStorageHandle(const LsSpoolmanReq& req, char* out, size_t out_size, int* status) {
  if (!status) return false;
  if (!s_inited) {
    const char* code = "LS-14";
    const char* msg = "storage not ready";
    if (s_last_boot == LS_ERR_NO_CARD) { code = "LS-02"; msg = "card missing"; }
    else if (s_last_boot == LS_ERR_CARD_BAD) { code = "LS-03"; msg = "card not readable"; }
    else if (s_last_boot == LS_ERR_NO_STAND) { code = "LS-06"; msg = "no valid stand"; }
    else if (s_last_boot == LS_ERR_FORMAT_NEWER) { code = "LS-12"; msg = "firmware too old"; }
    snprintf(out, out_size, "{\"message\":\"%s\",\"code\":\"%s\"}", msg, code);
    *status = 503;
    return true;
  }
  if (!s_dev || !s_lock) return false;
  // Loading guard first: archive operations may never touch a half loaded store.
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const bool loading = s_dev->loading;
  xSemaphoreGive(s_lock);
  if (loading) {
    snprintf(out, out_size, "{\"message\":\"loading\",\"code\":\"LS-20\"}");
    *status = 503; return true;
  }
  if (req.method && req.path) {
    const bool single = !strncmp(req.path, "/api/v1/spool/", 14) && !strchr(req.path + 14, '/');
    if (single && strcmp(req.method, "PATCH") == 0) {
      bool want = false;
      if (lsBodyArchived(req.body, req.body_len, &want)) {
        const uint32_t id = (uint32_t)atol(req.path + 14);
        if (!id) { *status = 400; return true; }
        if (lsBodyHasOtherFields(req.body, req.body_len)) {
          char stripped[512];
          lsStripArchived(req.body, req.body_len, stripped, sizeof(stripped));
          LsSpoolmanReq r2 = req;
          r2.body = (const uint8_t*)stripped;
          r2.body_len = strlen(stripped);
          if (want) {
            if (!localStorageHandle(r2, out, out_size, status) || *status < 200 || *status >= 300) return true;
            return archRequestSync(id, 1, out, out_size, status);
          }
          if (!archRequestSync(id, 2, out, out_size, status) || *status < 200 || *status >= 300) return true;
          return localStorageHandle(r2, out, out_size, status);
        }
        if (archRequestSync(id, want ? 1 : 2, out, out_size, status)) return true;
      }
    }
    if (single && strcmp(req.method, "DELETE") == 0) {
      const uint32_t id = (uint32_t)atol(req.path + 14);
      bool active = false;
      xSemaphoreTake(s_lock, portMAX_DELAY);
      active = lsStoreFindSpoolById(s_dev->store, id) >= 0;
      xSemaphoreGive(s_lock);
      if (!active && id && archRequestSync(id, 3, out, out_size, status)) return true;
    }
  }
  xSemaphoreTake(s_lock, portMAX_DELAY);
  LsCatalogIo cio = { nullptr, nullptr, 0 };
  if (s_cat_slot >= 0 || s_cat_damaged) {
    cio.read = catHwRead;
    cio.size = (uint32_t)LS_CATALOG_FILE_BYTES;
  }
  char base[96];
  (void)localInventoryBaseUrl(base, sizeof(base));
  const bool is_measure = req.path && strstr(req.path, "/measure") != nullptr;
  const uint8_t prev_source = s_cur_source;
  s_cur_source = is_measure ? LS_SOURCE_TAG : LS_SOURCE_WEB;
  LsSpoolmanCtx ctx = { s_dev->store, s_dev->archive, commitRaw, nullptr, cio,
                        base[0] ? base : nullptr, archFindTag, archFindId, archReadCb };
  const int code = lsSpoolmanHandle(ctx, req, out, out_size);
  s_cur_source = prev_source;
  if (code >= 400) {
    char ec[6];
    lsSpoolmanLastError(ctx, ec);
    if (ec[0]) noteErr(ec);
  }
  xSemaphoreGive(s_lock);
  *status = code;
  return true;
}
void localInventoryLock() { if (s_lock) xSemaphoreTake(s_lock, portMAX_DELAY); }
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
bool localInventorySetAck(uint32_t seq, const char* name) {
  if (!s_inited || !s_dev || !s_lock) return false;
  xSemaphoreTake(s_lock, portMAX_DELAY);
  const bool ok = lsArchiveSetAck(s_dev, seq, name);
  xSemaphoreGive(s_lock);
  return ok;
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
    (unsigned)millis(), (unsigned)esp_get_free_heap_size(),
    (unsigned)esp_get_minimum_free_heap_size(),
    (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
    (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM),
    (s_dev && s_dev->import_store) ? "true" : "false");
}
