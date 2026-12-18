#include "hardware/local_storage_hw.h"

#include <stdio.h>

#include "services/local_archive.h"

// Archive checks used by the weiche before an archive/restore PATCH. Kept in
// their own unit so local_storage_hw.cpp stays under its line limit.

int localArchivePreflight(uint32_t id, char* out, size_t n) {
  int code = 0;
  localInventoryLock();
  LsStorage* dev = localInventoryDev();
  if (!dev || !dev->store || !dev->archive) {
    code = 503;
  } else {
    const int slot = lsStoreFindSpoolById(dev->store, id);
    if (slot < 0) {
      code = 404;
    } else if (dev->archive->count >= LS_MAX_ARCHIVE_SPOOLS) {
      code = 422;
    } else {
      LsSpoolRec sp;
      (void)lsStoreGetSpool(dev->store, slot, sp);
      if (lsArchiveFindByNumber(dev->archive, id) >= 0 ||
          lsArchiveKeyTaken(dev->archive, sp.ss_key)) code = 409;
      else if (!lsStorageJournalHasRoom(dev, LS_ENTRY_OVERHEAD + 5 + 300)) code = 503;
    }
  }
  localInventoryUnlock();
  if (code == 404) snprintf(out, n, "{\"message\":\"not found\",\"code\":\"\"}");
  else if (code == 422) snprintf(out, n, "{\"message\":\"archive full\",\"code\":\"LS-18\"}");
  else if (code == 409) snprintf(out, n, "{\"message\":\"already archived\",\"code\":\"\"}");
  else if (code == 503) snprintf(out, n, "{\"message\":\"buffer full\",\"code\":\"LS-05\"}");
  return code;
}

int localArchiveConflict(uint32_t id, const uint8_t* body, size_t len,
                         char* out, size_t n) {
  uint32_t rev = 0;
  if (!lsBodyRevSeqValue(body, len, &rev)) return 0;
  uint32_t cur = 0;
  bool have = false;
  localInventoryLock();
  LsStorage* dev = localInventoryDev();
  if (dev && dev->store) {
    const int slot = lsStoreFindSpoolById(dev->store, id);
    if (slot >= 0) {
      LsSpoolRec sp;
      if (lsStoreGetSpool(dev->store, slot, sp) == LS_OK) { cur = sp.rev_seq; have = true; }
    } else if (dev->archive) {
      const int ai = lsArchiveFindByNumber(dev->archive, id);
      if (ai >= 0) { cur = dev->archive->entries[ai].rev_seq; have = true; }
    }
  }
  localInventoryUnlock();
  if (!have || rev >= cur) return 0;
  snprintf(out, n, "{\"message\":\"spool changed\",\"code\":\"LS-19\"}");
  return 409;
}
