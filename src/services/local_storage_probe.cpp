#include "services/local_storage.h"

#include <string.h>

#include "services/local_store_internal.h"

// Read a stand head with a few retries so one transient card error does not
// turn into "no stand" (K1).
static bool readHead(const LsIo* io, const char* path, uint8_t hdr[LS_ST_DATA]) {
  for (int attempt = 0; attempt < 3; attempt++) {
    if (io->file_read(io->ctx, path, 0, hdr, LS_ST_DATA)) return true;
  }
  return false;
}

LsCardProbeInfo lsStorageProbeCard(const LsIo* io, const char* expected_id) {
  LsCardProbeInfo out = {};
  out.state = LS_CARD_NONE;
  if (!io || !io->file_exists || !io->file_read) return out;

  const bool marker = io->file_exists(io->ctx, LS_PATH_INFO) ||
                      io->file_exists(io->ctx, LS_PATH_STATE_A) ||
                      io->file_exists(io->ctx, LS_PATH_STATE_B);
  if (!marker) return out;

  bool any_newer = false, any_older = false, any_unreadable = false;
  bool have_valid = false;
  uint32_t best_seq = 0;
  char best_id[LS_INV_ID_CHARS + 1u] = "";
  for (uint8_t slot = 0; slot < 2; slot++) {
    char path[64];
    lsPathState(slot, path, sizeof(path));
    if (!io->file_exists(io->ctx, path)) continue;
    uint8_t hdr[LS_ST_DATA];
    if (!readHead(io, path, hdr)) { any_unreadable = true; continue; }
    if (lsGetU32(hdr + LS_ST_OFF_MAGIC) != LS_STATE_MAGIC) continue;
    const uint8_t ver = hdr[LS_ST_OFF_VERSION];
    if (ver > LS_FORMAT_VERSION) { any_newer = true; continue; }
    if (ver < LS_FORMAT_VERSION) { any_older = true; continue; }
    char id[LS_INV_ID_CHARS + 1u];
    memcpy(id, hdr + LS_ST_OFF_INV, LS_INV_ID_CHARS);
    id[LS_INV_ID_CHARS] = '\0';
    if (!lsKeyValid(id)) continue;
    const uint32_t seq = lsGetU32(hdr + LS_ST_OFF_SEQ);
    if (!have_valid || seq > best_seq) {
      have_valid = true;
      best_seq = seq;
      memcpy(best_id, id, sizeof(best_id));
    }
  }
  // A current stand stays usable even if the other slot was already written
  // by a newer firmware (mixed version after a downgrade).
  if (have_valid) {
    memcpy(out.inventory_id, best_id, sizeof(out.inventory_id));
    out.seq = best_seq;
    out.state = (expected_id && expected_id[0] &&
                 strncmp(expected_id, best_id, LS_INV_ID_CHARS) == 0)
                    ? LS_CARD_OWN : LS_CARD_FOREIGN;
    return out;
  }
  if (any_newer) { out.state = LS_CARD_NEWER; return out; }
  if (any_unreadable) { out.state = LS_CARD_UNREADABLE; return out; }
  if (any_older) { out.state = LS_CARD_OLDER; return out; }
  out.state = LS_CARD_BROKEN;
  return out;
}

bool lsStorageJournalWipe(const LsIo* io) {
  if (!io || !io->flash_erase) return false;
  for (uint32_t s = 0; s < LS_FLASH_SECTORS; s++) {
    if (!io->flash_erase(io->ctx, s)) return false;
  }
  return true;
}
