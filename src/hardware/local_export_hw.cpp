#include "hardware/local_export_hw.h"

#include <Arduino.h>
#include <SD.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "hardware/local_storage_hw.h"
#include "hardware/sd_logger.h"
#include "services/local_archive.h"
#include "services/local_export.h"
#include "services/local_storage.h"
#include "services/prefs_store.h"

static uint8_t* s_exp_buf = nullptr;
static uint32_t s_export_tried_ms = 0;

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
  if (!localStorageReady() || !localInventoryDev()) return false;
  if (!s_exp_buf) s_exp_buf = (uint8_t*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  if (!s_exp_buf) return false;
  const uint8_t last = prefsGetUChar("ls_export_slot", 0);
  const uint32_t slot = (last >= 1 && last < LS_EXPORT_SLOTS) ? last + 1u : 1u;
  char path[64];
  lsPathExportSlot(slot, path, sizeof(path));
  char lkey[16];
  snprintf(lkey, sizeof(lkey), "ls_elen%u", (unsigned)slot);
  // The slot keeps its fixed 4 MiB size on the card; the JSON length is
  // recorded and the download streams only that many bytes, so the loop never
  // fills a 4 MiB tail (first export used to block for seconds).
  File f = SD.open(path, "r+");
  if (!f) { logSDf("Export: slot %u could not be opened", (unsigned)slot); return false; }
  ExpFileSink sink = { &f, 0, true };
  localStorageLockRaw();
  const LsStore* st = localInventoryDev()->store;
  const uint32_t seq = st ? st->seq : 0;
  const time_t nowt = time(nullptr);
  const uint32_t stamp = nowt > 1000000000 ? (uint32_t)nowt : 0;
  LsExportOut eo = { stamp, (char*)s_exp_buf, 4096, expFileSink, &sink, localExportHistory, nullptr,
                     lsArchiveExportJson, localInventoryDev(), nullptr, localInventoryColdLoad,
                     localInventoryCommentGet };
  const bool ok = st && lsExportWrite(st, eo);
  localStorageUnlockRaw();
  const uint32_t data_len = (uint32_t)sink.written;
  f.close();
  if (!ok || !sink.ok) { logSDf("Export: slot %u failed after %u bytes", (unsigned)slot, (unsigned)sink.written); return false; }
  prefsPutUChar("ls_export_slot", (uint8_t)slot);
  prefsPutUInt("ls_export_seq", seq);
  prefsPutUInt(lkey, data_len);
  if (stamp) prefsPutUInt("ls_export_time", stamp);
  logSDf("Export: slot %u, %u bytes, seq %u", (unsigned)slot, (unsigned)data_len, (unsigned)seq);
  return true;
}
void localStorageMaybeDailyExport(bool calm) {
  if (!calm || !localStorageReady() || !localInventoryDev()) return;
  if ((uint32_t)(millis() - s_export_tried_ms) < 60000u && s_export_tried_ms != 0) return;
  localStorageLockRaw();
  const uint32_t seq = localInventoryDev()->store ? localInventoryDev()->store->seq : 0;
  const bool busy = localInventoryDev()->loading || localInventoryDev()->wr_phase != LS_WR_IDLE || localInventoryDev()->import_store != nullptr;
  localStorageUnlockRaw();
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
static uint8_t s_ota_state = 0;   // 0 idle, 1 running, 2 done, 3 failed
static uint8_t s_ota_phase = 0;   // 1 export next, 2 stand write
static uint8_t s_ota_pct = 0;
static void otaPrepTickInner() {
  if (s_ota_state != 1 || !localStorageReady() || !localInventoryDev()) return;
  if (s_ota_phase == 1) {
    localStorageLockRaw();
    const bool idle = !localInventoryDev()->loading && localInventoryDev()->wr_phase == LS_WR_IDLE;
    localStorageUnlockRaw();
    if (!idle) return;
    if (!exportSlotNow()) { s_ota_state = 3; return; }
    localStorageLockRaw();
    localInventoryDev()->force_write = 1;
    localStorageUnlockRaw();
    s_ota_phase = 2;
    s_ota_pct = 40;
    return;
  }
  localStorageLockRaw();
  const bool done = !localInventoryDev()->loading && localInventoryDev()->wr_phase == LS_WR_IDLE &&
                    localInventoryDev()->store && localInventoryDev()->store->seq <= localInventoryDev()->last_stand_seq;
  const bool failed = localInventoryDev()->card_failed != 0;
  const uint32_t piece = localInventoryDev()->wr_piece;
  localStorageUnlockRaw();
  if (done) { s_ota_state = 2; s_ota_pct = 100; }
  else if (failed) s_ota_state = 3;
  else {
    uint32_t p = 40 + (piece * 60u) / LS_STATE_PIECES;
    s_ota_pct = (uint8_t)(p > 99 ? 99 : p);
  }
}
void localInventoryOtaPrepareStart() {
  if (!localStorageReady() || !localInventoryDev()) { s_ota_state = 2; s_ota_pct = 100; return; }
  s_ota_state = 1;
  s_ota_phase = 1;
  s_ota_pct = 0;
}
uint8_t localInventoryOtaPrepareStatus(uint8_t* pct) {
  if (pct) *pct = s_ota_pct;
  return s_ota_state;
}
void localInventoryPrepareOta() {
  if (!localStorageReady() || !localInventoryDev()) return;
  localInventoryOtaPrepareStart();
  const uint32_t start = millis();
  for (int i = 0; i < 8000 && s_ota_state == 1 && millis() - start < 15000; i++) {
    otaPrepTickInner();
    localStorageLockRaw();
    if (s_ota_phase == 2) lsStorageStep(localInventoryDev(), true, (uint32_t)millis());
    localStorageUnlockRaw();
    delay(1);
  }
  logSD(s_ota_state == 2 ? "Local inventory: fresh stand and export slot before OTA"
                          : "LS E OTA preparation failed");
}

void localStorageOtaPrepTick() { otaPrepTickInner(); }
