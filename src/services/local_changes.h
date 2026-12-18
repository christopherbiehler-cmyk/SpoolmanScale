#pragma once

#include <stdint.h>

#include "services/local_store.h"

// Change list logic (N-26, N-27): the next change after a seq from the active
// store, the archive index and the deletion mark ring, or 0 when none is
// left. Archive and restore are upserts (archived true/false), never deletion
// marks; marks belong to final deletion only.
struct LsChange {
  uint32_t seq;
  uint8_t type;
  bool del;
  bool archived;
  uint32_t id;
  char key[LS_KEY_CHARS + 1u];
};

bool lsStoreNextChange(const LsStore* st, const LsArchiveIndex* arch,
                       uint32_t cursor, LsChange* out);
