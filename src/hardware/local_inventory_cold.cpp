#include "hardware/local_storage_hw.h"

#include <esp_heap_caps.h>
#include <string.h>

// Callers hold the inventory lock around requests and streaming reads, so
// these PSRAM scratch buffers and the shared dev->load_buf are serialised
// with the loop's storage steps and direct SD reads cannot race with them.
static char* s_comment_buf[3] = { nullptr, nullptr, nullptr };

static int commentSlotIndex(uint8_t type) {
  if (type == LS_TYPE_SPOOL) return 0;
  if (type == LS_TYPE_FILAMENT) return 1;
  return 2;
}

static bool ensureCommentBufs() {
  if (s_comment_buf[0]) return true;
  s_comment_buf[0] = (char*)heap_caps_malloc(3u * LS_COMMENT_BUF_BYTES, MALLOC_CAP_SPIRAM);
  if (!s_comment_buf[0]) return false;
  s_comment_buf[1] = s_comment_buf[0] + LS_COMMENT_BUF_BYTES;
  s_comment_buf[2] = s_comment_buf[0] + 2u * LS_COMMENT_BUF_BYTES;
  return true;
}


bool localInventoryColdLoad(void* ctx, uint8_t type, int slot, void* rec) {
  (void)ctx;
  LsStorage* dev = localInventoryDev();
  if (!dev || slot < 0 || !rec) return false;
  return lsStorageColdRead(dev, type, (uint32_t)slot, rec) == LS_OK;
}

bool localInventoryColdSave(void* ctx, uint8_t type, int slot, const void* rec) {
  (void)ctx;
  LsStorage* dev = localInventoryDev();
  if (!dev || slot < 0 || !rec) return false;
  return lsStorageColdWrite(dev, type, (uint32_t)slot, rec) == LS_OK;
}

const char* localInventoryCommentGet(void* ctx, uint8_t type, int slot) {
  (void)ctx;
  LsStorage* dev = localInventoryDev();
  const int idx = commentSlotIndex(type);
  if (!dev || slot < 0 || !ensureCommentBufs()) return "";
  s_comment_buf[idx][0] = '\0';
  if (lsStorageCommentReadFor(dev, type, (uint32_t)slot, s_comment_buf[idx], LS_COMMENT_BUF_BYTES) != LS_OK)
    return "";
  return s_comment_buf[idx];
}

bool localInventoryCommentSet(void* ctx, uint8_t type, int slot, const char* text) {
  (void)ctx;
  LsStorage* dev = localInventoryDev();
  if (!dev || slot < 0) return false;
  return lsStorageCommentWriteFor(dev, type, (uint32_t)slot, text ? text : "") == LS_OK;
}

const char* localInventoryArchiveCommentGet(void* ctx, uint32_t slot, uint8_t which) {
  (void)ctx;
  LsStorage* dev = localInventoryDev();
  if (!dev || which > 2 || !ensureCommentBufs()) return "";
  s_comment_buf[which][0] = '\0';
  if (lsStorageArchiveCommentRead(dev, slot, which, s_comment_buf[which], LS_COMMENT_BUF_BYTES) != LS_OK)
    return "";
  return s_comment_buf[which];
}
