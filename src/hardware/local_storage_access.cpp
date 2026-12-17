#include "hardware/local_storage_hw.h"

// Streaming spool-list context: fills only the store and the label QR base url
// (the streaming list never writes and never touches the archive). Kept in its
// own unit so local_storage_hw.cpp stays under its line limit.
bool localStorageSpoolmanCtx(LsSpoolmanCtx* out) {
  if (!out || !localStorageReady()) return false;
  LsStorage* dev = localInventoryDev();
  if (!dev) return false;
  // Persistent: the cursor outlives this call and jwSpool() reads the base url
  // while emitting each chunk, so it must not point at a stack frame.
  static char base[96];
  (void)localInventoryBaseUrl(base, sizeof(base));
  LsCatalogIo cio = { nullptr, nullptr, 0 };
  *out = { dev->store, dev->archive, nullptr, nullptr, cio,
           base[0] ? base : nullptr, nullptr, nullptr, nullptr };
  return true;
}
