#pragma once

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "services/local_storage.h"

// RAM stand-in for the card and the 64 KB flash journal, shared by the host
// tests of the local storage layer (P2). Mutating calls go through the power
// cut counter: with ops_left == 0 the next mutation dies cleanly, or writes
// half of its bytes when partial is set. Flash writes clear bits like NOR.
struct SimCard {
  uint8_t info[LS_INFO_FILE_BYTES];
  uint8_t readme[LS_README_FILE_BYTES];
  uint8_t state[2][LS_STATE_FILE_BYTES];
  uint8_t archive[LS_ARCHIVE_FILE_BYTES];
  uint8_t archive_index[LS_ARCHIVE_INDEX_FILE_BYTES];
  uint8_t archive_new[LS_ARCHIVE_FILE_BYTES];
  uint8_t archive_index_new[LS_ARCHIVE_INDEX_FILE_BYTES];
  uint8_t comments[LS_COMMENTS_FILE_BYTES];
  uint8_t filament_comments[LS_FILAMENT_COMMENTS_FILE_BYTES];
  uint8_t vendor_comments[LS_VENDOR_COMMENTS_FILE_BYTES];
  uint8_t vendor_cold[LS_VENDOR_COLD_FILE_BYTES];
  uint8_t filament_cold[LS_FILAMENT_COLD_FILE_BYTES];
  uint8_t spool_cold[LS_SPOOL_COLD_FILE_BYTES];
  uint8_t comments_new[LS_COMMENTS_FILE_BYTES];
  uint8_t filament_comments_new[LS_FILAMENT_COMMENTS_FILE_BYTES];
  uint8_t vendor_comments_new[LS_VENDOR_COMMENTS_FILE_BYTES];
  uint8_t vendor_cold_new[LS_VENDOR_COLD_FILE_BYTES];
  uint8_t filament_cold_new[LS_FILAMENT_COLD_FILE_BYTES];
  uint8_t spool_cold_new[LS_SPOOL_COLD_FILE_BYTES];
  uint8_t history[2][LS_HISTORY_FILE_BYTES];
  uint8_t exports[LS_EXPORT_SLOTS][LS_EXPORT_SLOT_BYTES];
  uint8_t catalog[2][LS_CATALOG_FILE_BYTES];
  uint8_t flash[LS_FLASH_BUFFER_BYTES];

  uint8_t files_present[40];  // 0 info, 1 readme, 2/3 state, 4 archive, 5 index, 6 comments,
                              // 7/8 history, 9/10 catalog, 11..17 exports, 19/20 archive new,
                              // 21..25 cold and comment files, 26..31 staged *.new files
  uint8_t card_present;
  uint8_t fail_create;
  int ops_left;    // -1 means no cut armed
  uint8_t dead;
  uint8_t partial;
  int op_count;
};

static inline int simFileId(const char* path) {
  static const char HIST_PREFIX[] = "/spoolmanscale/inventory/history_";
  static const char SLOT_PREFIX[] = "/spoolmanscale/export/slot_";
  if (!strcmp(path, LS_PATH_INFO)) return 0;
  if (!strcmp(path, LS_PATH_README)) return 1;
  if (!strcmp(path, LS_PATH_STATE_A)) return 2;
  if (!strcmp(path, LS_PATH_STATE_B)) return 3;
  if (!strcmp(path, LS_PATH_ARCHIVE)) return 4;
  if (!strcmp(path, LS_PATH_ARCHIVE_INDEX)) return 5;
  if (!strcmp(path, LS_PATH_ARCHIVE_NEW)) return 19;
  if (!strcmp(path, LS_PATH_ARCHIVE_INDEX_NEW)) return 20;
  if (!strcmp(path, LS_PATH_COMMENTS)) return 6;
  if (!strcmp(path, LS_PATH_VENDOR_COLD)) return 21;
  if (!strcmp(path, LS_PATH_FILAMENT_COLD)) return 22;
  if (!strcmp(path, LS_PATH_SPOOL_COLD)) return 23;
  if (!strcmp(path, LS_PATH_FILAMENT_COMMENTS)) return 24;
  if (!strcmp(path, LS_PATH_VENDOR_COMMENTS)) return 25;
  if (!strcmp(path, LS_PATH_COMMENTS_NEW)) return 26;
  if (!strcmp(path, LS_PATH_FILAMENT_COMMENTS_NEW)) return 27;
  if (!strcmp(path, LS_PATH_VENDOR_COMMENTS_NEW)) return 28;
  if (!strcmp(path, LS_PATH_VENDOR_COLD_NEW)) return 29;
  if (!strcmp(path, LS_PATH_FILAMENT_COLD_NEW)) return 30;
  if (!strcmp(path, LS_PATH_SPOOL_COLD_NEW)) return 31;
  if (!strncmp(path, HIST_PREFIX, sizeof(HIST_PREFIX) - 1)) {
    const int n = atoi(path + sizeof(HIST_PREFIX) - 1);
    return (n >= 1 && n <= 2) ? 6 + n : -1;
  }
  if (!strcmp(path, LS_PATH_CATALOG_A)) return 9;
  if (!strcmp(path, LS_PATH_CATALOG_B)) return 10;
  if (!strncmp(path, SLOT_PREFIX, sizeof(SLOT_PREFIX) - 1)) {
    const int n = atoi(path + sizeof(SLOT_PREFIX) - 1);
    return (n >= 1 && n <= (int)LS_EXPORT_SLOTS) ? 11 + n : -1;
  }
  return -1;
}

static inline uint8_t* simFileBuf(SimCard* c, int id, uint32_t* size) {
  switch (id) {
    case 0: *size = sizeof(c->info); return c->info;
    case 1: *size = sizeof(c->readme); return c->readme;
    case 2: *size = sizeof(c->state[0]); return c->state[0];
    case 3: *size = sizeof(c->state[1]); return c->state[1];
    case 4: *size = sizeof(c->archive); return c->archive;
    case 5: *size = sizeof(c->archive_index); return c->archive_index;
    case 19: *size = sizeof(c->archive_new); return c->archive_new;
    case 20: *size = sizeof(c->archive_index_new); return c->archive_index_new;
    case 6: *size = sizeof(c->comments); return c->comments;
    case 21: *size = sizeof(c->vendor_cold); return c->vendor_cold;
    case 22: *size = sizeof(c->filament_cold); return c->filament_cold;
    case 23: *size = sizeof(c->spool_cold); return c->spool_cold;
    case 24: *size = sizeof(c->filament_comments); return c->filament_comments;
    case 25: *size = sizeof(c->vendor_comments); return c->vendor_comments;
    case 26: *size = sizeof(c->comments_new); return c->comments_new;
    case 27: *size = sizeof(c->filament_comments_new); return c->filament_comments_new;
    case 28: *size = sizeof(c->vendor_comments_new); return c->vendor_comments_new;
    case 29: *size = sizeof(c->vendor_cold_new); return c->vendor_cold_new;
    case 30: *size = sizeof(c->filament_cold_new); return c->filament_cold_new;
    case 31: *size = sizeof(c->spool_cold_new); return c->spool_cold_new;
    case 7: *size = sizeof(c->history[0]); return c->history[0];
    case 8: *size = sizeof(c->history[1]); return c->history[1];
    case 9: *size = sizeof(c->catalog[0]); return c->catalog[0];
    case 10: *size = sizeof(c->catalog[1]); return c->catalog[1];
    default:
      if (id >= 12 && id <= 11 + (int)LS_EXPORT_SLOTS) {
        *size = sizeof(c->exports[0]);
        return c->exports[id - 12];
      }
      *size = 0;
      return nullptr;
  }
}

// 0 dead, 1 cut cleanly, 2 cut with half a write, 3 proceed.
static inline int simBeginOp(SimCard* c) {
  if (c->dead) return 0;
  c->op_count++;
  if (c->ops_left == 0) {
    c->dead = 1;
    return c->partial ? 2 : 1;
  }
  if (c->ops_left > 0) c->ops_left--;
  return 3;
}

static inline bool simFlashRead(void* ctx, uint32_t off, uint8_t* buf, uint32_t len) {
  SimCard* c = (SimCard*)ctx;
  if (off > LS_FLASH_BUFFER_BYTES || len > LS_FLASH_BUFFER_BYTES - off) return false;
  memcpy(buf, c->flash + off, len);
  return true;
}

static inline bool simFlashWrite(void* ctx, uint32_t off, const uint8_t* buf, uint32_t len) {
  SimCard* c = (SimCard*)ctx;
  if (off > LS_FLASH_BUFFER_BYTES || len > LS_FLASH_BUFFER_BYTES - off) return false;
  const int r = simBeginOp(c);
  if (r == 0 || r == 1) return false;
  const uint32_t n = r == 2 ? len / 2 : len;
  for (uint32_t i = 0; i < n; i++) c->flash[off + i] &= buf[i];
  return r == 3;
}

static inline bool simFlashErase(void* ctx, uint32_t sector) {
  SimCard* c = (SimCard*)ctx;
  if (sector >= LS_FLASH_SECTORS) return false;
  const int r = simBeginOp(c);
  if (r == 0 || r == 1) return false;
  const uint32_t base = sector * LS_FLASH_SECTOR_BYTES;
  const uint32_t n = r == 2 ? LS_FLASH_SECTOR_BYTES / 2 : LS_FLASH_SECTOR_BYTES;
  memset(c->flash + base, 0xFF, n);
  return r == 3;
}

static inline bool simDirEnsure(void* ctx, const char* path) {
  (void)path;
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present || c->fail_create) return false;
  return true;
}

static inline bool simFileExists(void* ctx, const char* path) {
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present) return false;
  const int id = simFileId(path);
  return id >= 0 && c->files_present[id] != 0;
}

static inline bool simFileCreate(void* ctx, const char* path, uint32_t size) {
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present || c->fail_create) return false;
  const int id = simFileId(path);
  if (id < 0) return false;
  uint32_t cap = 0;
  uint8_t* buf = simFileBuf(c, id, &cap);
  if (!buf || cap != size) return false;
  const int r = simBeginOp(c);
  if (r == 0 || r == 1) return false;
  if (c->files_present[id]) return false;
  memset(buf, 0, cap);
  c->files_present[id] = 1;
  return true;
}

static inline bool simFileSize(void* ctx, const char* path, uint32_t* out) {
  SimCard* c = (SimCard*)ctx;
  const int id = simFileId(path);
  if (id < 0 || !c->files_present[id]) return false;
  uint32_t cap = 0;
  simFileBuf(c, id, &cap);
  if (out) *out = cap;
  return true;
}

static inline bool simFileRead(void* ctx, const char* path, uint32_t off, uint8_t* buf, uint32_t len) {
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present) return false;
  const int id = simFileId(path);
  if (id < 0 || !c->files_present[id]) return false;
  uint32_t cap = 0;
  uint8_t* fb = simFileBuf(c, id, &cap);
  if (!fb || off > cap || len > cap - off) return false;
  memcpy(buf, fb + off, len);
  return true;
}

static inline bool simFileWrite(void* ctx, const char* path, uint32_t off, const uint8_t* buf, uint32_t len) {
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present) return false;
  const int id = simFileId(path);
  if (id < 0 || !c->files_present[id]) return false;
  uint32_t cap = 0;
  uint8_t* fb = simFileBuf(c, id, &cap);
  if (!fb || off > cap || len > cap - off) return false;
  const int r = simBeginOp(c);
  if (r == 0 || r == 1) return false;
  const uint32_t n = r == 2 ? len / 2 : len;
  memcpy(fb + off, buf, n);
  return r == 3;
}

static inline bool simFileRemove(void* ctx, const char* path) {
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present) return false;
  const int id = simFileId(path);
  if (id < 0 || !c->files_present[id]) return false;
  const int r = simBeginOp(c);
  if (r == 0 || r == 1) return false;
  c->files_present[id] = 0;
  return r == 3;
}

static inline bool simFileRename(void* ctx, const char* from, const char* to) {
  SimCard* c = (SimCard*)ctx;
  if (!c->card_present) return false;
  const int a = simFileId(from), b = simFileId(to);
  if (a < 0 || b < 0 || !c->files_present[a]) return false;
  uint32_t ca = 0, cb = 0;
  uint8_t* ba = simFileBuf(c, a, &ca);
  uint8_t* bb = simFileBuf(c, b, &cb);
  if (!ba || !bb || ca != cb) return false;
  if (c->files_present[b]) c->files_present[b] = 0;
  memcpy(bb, ba, ca);
  c->files_present[b] = 1;
  c->files_present[a] = 0;
  return true;
}

static inline void simBind(LsIo* io, SimCard* c) {
  memset(io, 0, sizeof(*io));
  io->ctx = c;
  io->flash_read = simFlashRead;
  io->flash_write = simFlashWrite;
  io->flash_erase = simFlashErase;
  io->dir_ensure = simDirEnsure;
  io->file_exists = simFileExists;
  io->file_create = simFileCreate;
  io->file_size = simFileSize;
  io->file_read = simFileRead;
  io->file_write = simFileWrite;
  io->file_remove = simFileRemove;
  io->file_rename = simFileRename;
  io->card_present = c->card_present;
}

static inline void simArmCut(SimCard* c, int ops, bool partial) {
  c->ops_left = ops;
  c->dead = 0;
  c->partial = partial ? 1 : 0;
  c->op_count = 0;
}

static inline void simDisarm(SimCard* c) {
  c->ops_left = -1;
  c->dead = 0;
  c->partial = 0;
}
