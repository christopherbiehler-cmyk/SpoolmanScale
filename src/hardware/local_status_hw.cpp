#include "hardware/local_storage_hw.h"

#include <string.h>

#include "hardware/local_storage_hw.h"
#include "services/local_archive.h"
#include "services/local_storage.h"
#include "services/local_store_internal.h"

bool localInventorySetAck(uint32_t seq, const char* name) {
  LsStorage* dev = localInventoryDev();
  if (!dev) return false;
  localStorageLockRaw();
  const bool ok = lsArchiveSetAck(dev, seq, name);
  localStorageUnlockRaw();
  return ok;
}
int32_t localStorageActiveSpoolCount() {
  if (!localStorageReady()) return -1;
  LsStorage* dev = localInventoryDev();
  if (!dev) return -1;
  localStorageLockRaw();
  int32_t count = 0;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    if (lsRecordEmpty(dev->store->spools[i])) continue;
    LsSpoolRec s;
    if (lsStoreGetSpool(dev->store, (int)i, s) == LS_OK && !s.archived) count++;
  }
  localStorageUnlockRaw();
  return count;
}
int32_t localStorageWitnessSpoolId() {
  if (!localStorageReady()) return 0;
  LsStorage* dev = localInventoryDev();
  if (!dev) return 0;
  localStorageLockRaw();
  int32_t max_id = 0;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    if (lsRecordEmpty(dev->store->spools[i])) continue;
    LsSpoolRec s;
    if (lsStoreGetSpool(dev->store, (int)i, s) == LS_OK && !s.archived && (int32_t)s.id > max_id)
      max_id = (int32_t)s.id;
  }
  localStorageUnlockRaw();
  return max_id;
}
