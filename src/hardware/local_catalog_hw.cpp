#include "hardware/local_storage_hw.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <string.h>

#include "hardware/sd_logger.h"
#include "services/local_catalog.h"
#include "services/loop_task.h"
#include "services/local_store_internal.h"

// ------------------------------------------------------------
//  Filament catalog on the card: state, upload, refresh, reads.
//  Moved out of local_storage_hw.cpp to keep that file under its line limit.
//  The loop runs localCatalogTick() once per pass; reads are parked here and
//  performed through the file I/O of the storage layer.
// ------------------------------------------------------------

#define LS_CAT_UP_BUF_BYTES 4096u
static int s_cat_slot = -1;
static bool s_cat_damaged = false;
static LsCatalogHdr s_cat_hdr = {};
static bool s_cat_scanned = false;
static volatile bool s_cat_req = false;
static uint32_t s_cat_req_off = 0;
static uint32_t s_cat_req_len = 0;
static uint8_t* s_cat_req_dst = nullptr;
static volatile uint32_t s_cat_req_res = 0;
static SemaphoreHandle_t s_cat_done = nullptr;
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

static LsIo& catIo() { return *localStorageIo(); }

static const char* catalogPath(int slot) {
  return slot == 0 ? LS_PATH_CATALOG_A : LS_PATH_CATALOG_B;
}

bool localCatalogInit() {
  s_cat_done = xSemaphoreCreateBinary();
  s_cat_req_mtx = xSemaphoreCreateMutex();
  return s_cat_done && s_cat_req_mtx;
}

void localCatalogResetScan() { s_cat_scanned = false; }

void localCatalogRefresh() {
  s_cat_slot = -1;
  s_cat_damaged = false;
  memset(&s_cat_hdr, 0, sizeof(s_cat_hdr));
  if (!catIo().file_read) return;
  bool any = false;
  for (int i = 0; i < 2; i++) {
    if (catIo().file_exists && catIo().file_exists(catIo().ctx, catalogPath(i))) any = true;
  }
  for (int i = 0; i < 2; i++) {
    uint8_t hdr[LS_CATALOG_HEADER_BYTES];
    if (!catIo().file_read(catIo().ctx, catalogPath(i), 0, hdr, sizeof(hdr))) continue;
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
  if (!catIo().file_write(catIo().ctx, catalogPath(s_cat_up_slot), s_cat_up_woff,
                          s_cat_up_buf, s_cat_up_buflen))
    s_cat_up_failed = true;
  s_cat_up_woff += s_cat_up_buflen;
  s_cat_up_buflen = 0;
}

bool localCatalogUploadBegin(uint32_t total_len) {
  (void)total_len;
  if (!localStorageReady() || !catIo().file_write) return false;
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
    ok = catIo().file_write(catIo().ctx, catalogPath(s_cat_up_slot), 0,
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
  // Loop path: read directly, never wait on a semaphore only the loop gives (K4b).
  if (onLoopTask()) {
    return catIo().file_read && catIo().file_read(catIo().ctx, catalogPath(s_cat_slot), off, buf, len);
  }
  if (xSemaphoreTake(s_cat_req_mtx, pdMS_TO_TICKS(2000)) != pdTRUE) return false;
  (void)xSemaphoreTake(s_cat_done, 0);   // drop a stale give
  s_cat_req_off = off;
  s_cat_req_len = len;
  s_cat_req_dst = buf;
  s_cat_req_res = 0;
  s_cat_req = true;
  const bool got = xSemaphoreTake(s_cat_done, pdMS_TO_TICKS(5000)) == pdTRUE;
  if (!got) s_cat_req = false;
  const bool ok = got && (s_cat_req_res == len);
  xSemaphoreGive(s_cat_req_mtx);
  return ok;
}

// The loop half of a parked catalog read (localCatalogReadSync).
void localCatalogTick() {
  if (s_cat_req && catIo().file_read) {
    const uint32_t off = s_cat_req_off;
    const uint32_t len = s_cat_req_len;
    uint8_t* dst = s_cat_req_dst;
    bool ok = s_cat_slot >= 0 &&
              catIo().file_read(catIo().ctx, catalogPath(s_cat_slot), off, dst, len);
    s_cat_req_res = ok ? len : 0;
    s_cat_req = false;
    xSemaphoreGive(s_cat_done);
  }
}

// Scans the catalog once after the storage comes up.
void localCatalogScanIfNeeded() {
  if (!localStorageReady() || s_cat_scanned) return;
  s_cat_scanned = true;
  localCatalogRefresh();
}

int localStorageCatalogStatus() {
  if (s_cat_slot >= 0) return 1;
  return s_cat_damaged ? 2 : 0;
}

bool localStorageCatalogIo(LsCatalogIo* out) {
  if (!out) return false;
  out->ctx = nullptr;
  out->read = nullptr;
  out->size = 0;
  if (s_cat_slot < 0 && !s_cat_damaged) return false;
  out->read = catHwRead;
  out->size = (uint32_t)LS_CATALOG_FILE_BYTES;
  return true;
}

bool localStorageTestCorruptCatalog() {
  if (!localStorageReady() || !catIo().file_write || !catIo().file_exists) return false;
  const int slot = s_cat_slot >= 0 ? s_cat_slot : 0;
  if (!catIo().file_exists(catIo().ctx, catalogPath(slot))) return false;
  uint8_t bad[8] = { 0 };
  if (!catIo().file_write(catIo().ctx, catalogPath(slot), 0, bad, sizeof(bad))) return false;
  localCatalogRefresh();
  logSD("Catalog: header corrupted by test route");
  return true;
}
