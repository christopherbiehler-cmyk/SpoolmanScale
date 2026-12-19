#include "hardware/local_storage_hw.h"

#include <stdio.h>
#include <string.h>

#include "hardware/local_storage_hw.h"
#include "services/local_storage.h"
#include "services/local_store_internal.h"

uint32_t localInventoryHistoryUsed() {
  if (!localStorageReady() || !localInventoryDev()) return 0;
  const uint32_t per = LS_HISTORY_FILE_BYTES / LS_HISTORY_EVENT_BYTES;
  const uint32_t prev = localInventoryDev()->hist_file > 1 ? (localInventoryDev()->hist_file - 1) * per : 0;
  return (prev + localInventoryDev()->hist_used / LS_HISTORY_EVENT_BYTES) * LS_HISTORY_EVENT_BYTES;
}
bool localInventoryHistoryRead(uint32_t index, LsHistoryEvent* out) {
  if (!out || !localStorageReady() || !localInventoryDev() || !localStorageIo()->file_read) return false;
  const uint32_t per = LS_HISTORY_FILE_BYTES / LS_HISTORY_EVENT_BYTES;
  const uint32_t file = 1 + index / per;
  const uint32_t slot = index % per;
  if (file > localInventoryDev()->hist_file) return false;
  if (file == localInventoryDev()->hist_file && slot * LS_HISTORY_EVENT_BYTES >= localInventoryDev()->hist_used) return false;
  char pth[64];
  lsPathHistoryFile(file, pth, sizeof(pth));
  uint8_t buf[LS_HISTORY_EVENT_BYTES];
  if (!localStorageIo()->file_read(localStorageIo()->ctx, pth, slot * LS_HISTORY_EVENT_BYTES, buf, sizeof(buf))) return false;
  return lsHistoryDecode(buf, sizeof(buf), *out) == LS_OK;
}

