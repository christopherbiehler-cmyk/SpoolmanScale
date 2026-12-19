#include "hardware/local_storage_hw.h"

// Streaming spool-list context: fills only the store and the label QR base url
// (and the archive callbacks, so allow_archived=true works on this path too).
// Kept in its own unit so local_storage_hw.cpp stays under its line limit.
bool localStorageSpoolmanCtx(LsSpoolmanCtx* out) {
  if (!out) return false;
  LsStore* store = nullptr;
  LsArchiveIndex* archive = nullptr;
  // Reader hold keeps the old store alive if an import commits while the
  // stream is running (Review #1).
  if (!localStorageAcquireReader(&store, &archive)) return false;
  // Persistent: the cursor outlives this call and jwSpool() reads the base url
  // while emitting each chunk, so it must not point at a stack frame.
  static char base[96];
  (void)localInventoryBaseUrl(base, sizeof(base));
  LsCatalogIo cio = { nullptr, nullptr, 0 };
  *out = { store, archive, nullptr, nullptr, cio,
           base[0] ? base : nullptr, localStorageArchiveFindTag,
           localStorageArchiveFindId, localStorageArchiveReadCb, nullptr,
           localInventoryColdLoad, localInventoryColdSave,
           localInventoryCommentGet, localInventoryCommentSet,
           localInventoryArchiveCommentGet };
  return true;
}
