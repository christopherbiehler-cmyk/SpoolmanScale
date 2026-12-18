#include "services/local_storage.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "services/local_store_internal.h"

#define LS_DIRTY_UNSET 0xFFFFFFFFu
#define LS_ARCHIVE_COUNT_RECOVER 0xFFFFFFFFu

static void archiveIndexHeader(uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES], uint32_t count);
static bool archiveHeaderValid(const uint8_t* h, uint32_t* count);


static const char README_TEXT[] =
  "SpoolmanScale local inventory files.\n"
  "Do not change these files by hand. Copy the whole folder to back the inventory up.\n";

// ------------------------------------------------------------
//  Card paths
// ------------------------------------------------------------

void lsPathState(uint8_t slot, char* out, size_t n) {
  snprintf(out, n, "%s", slot == 0 ? LS_PATH_STATE_A : LS_PATH_STATE_B);
}

void lsPathExportSlot(uint32_t slot, char* out, size_t n) {
  snprintf(out, n, "/spoolmanscale/export/slot_%u.json", (unsigned)slot);
}

void lsPathHistoryFile(uint32_t file, char* out, size_t n) {
  snprintf(out, n, "/spoolmanscale/inventory/history_%04u.bin", (unsigned)file);
}

bool lsStorageCardHasInventory(const LsIo* io) {
  if (!io || !io->file_exists) return false;
  return io->file_exists(io->ctx, LS_PATH_INFO) ||
         io->file_exists(io->ctx, LS_PATH_STATE_A) ||
         io->file_exists(io->ctx, LS_PATH_STATE_B);
}

// ------------------------------------------------------------
//  Small file helpers
// ------------------------------------------------------------

static bool writeReadme(const LsStorage* dev) {
  uint8_t buf[LS_README_FILE_BYTES];
  memset(buf, ' ', sizeof(buf));
  const size_t n = strlen(README_TEXT);
  memcpy(buf, README_TEXT, n < sizeof(buf) ? n : sizeof(buf) - 1);
  return dev->io->file_write(dev->io->ctx, LS_PATH_README, 0, buf, sizeof(buf));
}

LsStatus lsStorageWriteInfo(LsStorage* dev) {
  if (!dev || !dev->io || !dev->store) return LS_ERR_BAD_ARG;
  uint32_t count = 0;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    if (!lsRecordEmpty(dev->store->spools[i])) count++;
  }
  char buf[LS_INFO_FILE_BYTES];
  memset(buf, ' ', sizeof(buf));
  char id[LS_INV_ID_CHARS + 1u];
  snprintf(id, sizeof(id), "%s", dev->store->inventory_id);
  const int n = snprintf(buf, sizeof(buf),
                         "{\"format_version\":%u,\"inventory_id\":\"%s\",\"spools\":%u}",
                         (unsigned)LS_FORMAT_VERSION, id, (unsigned)count);
  if (n <= 0 || n >= (int)sizeof(buf)) return LS_ERR_IO;
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_INFO, 0, (const uint8_t*)buf, sizeof(buf)))
    return LS_ERR_IO;
  return LS_OK;
}

static void readInfoHint(LsStorage* dev) {
  char buf[LS_INFO_FILE_BYTES + 1u];
  if (!dev->io->file_read(dev->io->ctx, LS_PATH_INFO, 0, (uint8_t*)buf, LS_INFO_FILE_BYTES))
    return;
  buf[LS_INFO_FILE_BYTES] = '\0';
  const char* p = strstr(buf, "\"spools\":");
  if (p) dev->card_count_hint = (uint32_t)strtoul(p + 9, nullptr, 10);
}

// ------------------------------------------------------------
//  Flash journal (16 sectors of 4 KB)
// ------------------------------------------------------------

static bool journalHeaderRead(const LsIo* io, uint32_t sector, uint32_t* seq_out) {
  uint8_t hdr[LS_FLASH_SECTOR_HEADER_BYTES];
  if (!io->flash_read(io->ctx, sector * LS_FLASH_SECTOR_BYTES, hdr, sizeof(hdr))) return false;
  if (lsGetU32(hdr + LS_SEC_OFF_MAGIC) != LS_SECTOR_MAGIC) return false;
  if (hdr[LS_SEC_OFF_VERSION] != LS_FORMAT_VERSION) return false;
  if (lsGetU32(hdr + LS_SEC_OFF_CRC) != lsCrc32(hdr, LS_SEC_OFF_CRC)) return false;
  if (seq_out) *seq_out = lsGetU32(hdr + LS_SEC_OFF_SEQ);
  return true;
}

static bool journalHeaderWrite(const LsIo* io, uint32_t sector, uint32_t seq) {
  uint8_t hdr[LS_FLASH_SECTOR_HEADER_BYTES];
  memset(hdr, 0, sizeof(hdr));
  lsPutU32(hdr + LS_SEC_OFF_MAGIC, LS_SECTOR_MAGIC);
  hdr[LS_SEC_OFF_VERSION] = LS_FORMAT_VERSION;
  lsPutU32(hdr + LS_SEC_OFF_SEQ, seq);
  lsPutU32(hdr + LS_SEC_OFF_CRC, lsCrc32(hdr, LS_SEC_OFF_CRC));
  return io->flash_write(io->ctx, sector * LS_FLASH_SECTOR_BYTES, hdr, sizeof(hdr));
}

static void journalScan(LsStorage* dev) {
  LsJournal* j = &dev->j;
  memset(j, 0, sizeof(*j));
  const LsIo* io = dev->io;
  int latest = -1;
  uint32_t latest_hseq = 0, latest_end = LS_FLASH_SECTOR_HEADER_BYTES, max_hseq = 0;
  for (uint32_t s = 0; s < LS_FLASH_SECTORS; s++) {
    uint32_t hs = 0;
    if (!journalHeaderRead(io, s, &hs)) continue;
    if (hs > max_hseq) max_hseq = hs;
    if (!io->flash_read(io->ctx, s * LS_FLASH_SECTOR_BYTES, dev->load_buf, LS_FLASH_SECTOR_BYTES))
      continue;
    uint32_t pos = LS_FLASH_SECTOR_HEADER_BYTES;
    while (pos + LS_ENTRY_OVERHEAD <= LS_FLASH_SECTOR_BYTES) {
      LsEntryView v;
      size_t consumed = 0;
      if (lsEntryDecode(dev->load_buf + pos, LS_FLASH_SECTOR_BYTES - pos, v, &consumed) != LS_OK) break;
      if (v.seq > j->last_seq) j->last_seq = v.seq;
      if (dev->card_id[0] && strncmp(v.inventory_id, dev->card_id, LS_INV_ID_CHARS) != 0)
        dev->foreign_journal = 1;
      pos += (uint32_t)consumed;
    }
    if (latest < 0 || hs > latest_hseq) { latest = (int)s; latest_hseq = hs; latest_end = pos; }
  }
  if (latest >= 0) {
    j->started = 1;
    j->write_sector = (uint32_t)latest;
    j->write_off = latest_end;
    // A torn entry or partial erase leaves bytes that are not 0xFF after the
    // last valid entry. NOR flash cannot write over them, so this sector is
    // closed and the next append moves to the prepared next sector.
    if (latest_end < LS_FLASH_SECTOR_BYTES &&
        io->flash_read(io->ctx, (uint32_t)latest * LS_FLASH_SECTOR_BYTES, dev->load_buf, LS_FLASH_SECTOR_BYTES)) {
      for (uint32_t p = latest_end; p < LS_FLASH_SECTOR_BYTES; p++) {
        if (dev->load_buf[p] != 0xFF) { j->write_off = LS_FLASH_SECTOR_BYTES; break; }
      }
    }
    j->next_sector_seq = max_hseq + 1u;
  } else {
    j->started = 0;
    j->write_sector = 0;
    j->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
    j->next_sector_seq = 1;
  }
  j->released_seq = 0;
  j->next_ready = 0;
}

static bool sectorReleasable(LsStorage* dev, uint32_t sector) {
  if (!dev->io->flash_read(dev->io->ctx, sector * LS_FLASH_SECTOR_BYTES,
                           dev->load_buf, LS_FLASH_SECTOR_BYTES))
    return false;
  uint32_t pos = LS_FLASH_SECTOR_HEADER_BYTES;
  while (pos + LS_ENTRY_OVERHEAD <= LS_FLASH_SECTOR_BYTES) {
    LsEntryView v;
    size_t consumed = 0;
    if (lsEntryDecode(dev->load_buf + pos, LS_FLASH_SECTOR_BYTES - pos, v, &consumed) != LS_OK) break;
    if (v.seq > dev->j.released_seq) return false;
    pos += (uint32_t)consumed;
  }
  return true;
}

bool lsStorageJournalPrepare(LsStorage* dev) {
  if (!dev || !dev->io) return false;
  LsJournal* j = &dev->j;
  if (!j->started) {
    if (!dev->io->flash_erase(dev->io->ctx, 0)) return false;
    if (!journalHeaderWrite(dev->io, 0, 1)) return false;
    j->started = 1;
    j->write_sector = 0;
    j->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
    j->next_sector_seq = 2;
    j->next_ready = 0;
    return true;
  }
  if (j->next_ready) return true;
  const uint32_t next = (j->write_sector + 1u) % LS_FLASH_SECTORS;
  if (!sectorReleasable(dev, next)) return false;
  if (!dev->io->flash_erase(dev->io->ctx, next)) return false;
  if (!journalHeaderWrite(dev->io, next, j->next_sector_seq)) return false;
  j->next_sector_seq++;
  j->next_ready = 1;
  j->next_ready_sector = next;
  return true;
}

bool lsStorageJournalHasRoom(const LsStorage* dev, size_t len) {
  if (!dev || !dev->j.started || len > LS_FLASH_SECTOR_BYTES - LS_FLASH_SECTOR_HEADER_BYTES) return false;
  if ((uint64_t)dev->j.write_off + len <= LS_FLASH_SECTOR_BYTES) return true;
  return dev->j.next_ready != 0;
}

LsStatus lsStorageJournalAppend(LsStorage* dev, const uint8_t* entry, size_t len) {
  if (!dev || !dev->io || !entry) return LS_ERR_BAD_ARG;
  if (len < LS_ENTRY_OVERHEAD || len > LS_FLASH_SECTOR_BYTES - LS_FLASH_SECTOR_HEADER_BYTES)
    return LS_ERR_FULL;
  LsJournal* j = &dev->j;
  if (!j->started) return LS_ERR_FULL;
  if ((uint64_t)j->write_off + len > LS_FLASH_SECTOR_BYTES) {
    if (!j->next_ready) return LS_ERR_FULL;  // LS-05
    j->write_sector = j->next_ready_sector;
    j->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
    j->next_ready = 0;
  }
  const uint32_t off = j->write_sector * LS_FLASH_SECTOR_BYTES + j->write_off;
  if (!dev->io->flash_write(dev->io->ctx, off, entry, (uint32_t)len)) return LS_ERR_IO;
  j->write_off += (uint32_t)len;
  LsEntryView v;
  size_t consumed = 0;
  if (lsEntryDecode(entry, len, v, &consumed) == LS_OK && v.seq > j->last_seq) j->last_seq = v.seq;
  return LS_OK;
}

void lsStorageJournalRelease(LsStorage* dev, uint32_t upto_seq) {
  if (dev && upto_seq > dev->j.released_seq) dev->j.released_seq = upto_seq;
}

// ------------------------------------------------------------
//  Boot and background load
// ------------------------------------------------------------

static void journalReplay(LsStorage* dev, uint32_t base_seq) {
  const LsIo* io = dev->io;
  uint8_t secs[LS_FLASH_SECTORS];
  uint32_t seqs[LS_FLASH_SECTORS];
  int n = 0;
  for (uint32_t s = 0; s < LS_FLASH_SECTORS; s++) {
    uint32_t hs = 0;
    if (journalHeaderRead(io, s, &hs)) { secs[n] = (uint8_t)s; seqs[n] = hs; n++; }
  }
  for (int i = 1; i < n; i++) {
    uint8_t ks = secs[i];
    uint32_t kv = seqs[i];
    int k = i - 1;
    while (k >= 0 && seqs[k] > kv) { secs[k + 1] = secs[k]; seqs[k + 1] = seqs[k]; k--; }
    secs[k + 1] = ks;
    seqs[k + 1] = kv;
  }
  for (int i = 0; i < n; i++) {
    uint8_t* buf = dev->load_buf;
    if (!io->flash_read(io->ctx, (uint32_t)secs[i] * LS_FLASH_SECTOR_BYTES, buf, LS_FLASH_SECTOR_BYTES))
      continue;
    uint32_t pos = LS_FLASH_SECTOR_HEADER_BYTES;
    while (pos + LS_ENTRY_OVERHEAD <= LS_FLASH_SECTOR_BYTES) {
      LsEntryView v;
      size_t consumed = 0;
      if (lsEntryDecode(buf + pos, LS_FLASH_SECTOR_BYTES - pos, v, &consumed) != LS_OK) break;
      if (v.seq > base_seq && strncmp(v.inventory_id, dev->store->inventory_id, LS_INV_ID_CHARS) == 0) {
        (void)lsStoreApplyEntry(dev->store, buf + pos, consumed);
      }
      pos += (uint32_t)consumed;
    }
  }
}

static void loadStartSlot(LsStorage* dev, uint8_t slot) {
  dev->load_slot = slot;
  dev->load_phase = 1;
  dev->load_piece = 0;
  dev->load_crc_acc = lsCrc32Begin();
  dev->load_stored_crc = 0;
  dev->load_base = 0;
  dev->load_seq = 0;
  memset(dev->store, 0, sizeof(*dev->store));
}

static void loadStateFail(LsStorage* dev) {
  dev->slot_hdr_ok[dev->load_slot] = 0;
  const uint8_t other = (uint8_t)(dev->load_slot ^ 1u);
  if (!dev->load_fallback && dev->slot_hdr_ok[other]) {
    dev->load_fallback = 1;
    loadStartSlot(dev, other);
    return;
  }
  dev->loading = 0;
  dev->boot_status = LS_ERR_NO_STAND;
}

static void loadHistoryFindLatest(LsStorage* dev) {
  uint32_t latest = 1;
  for (uint32_t f = 1; f <= LS_HISTORY_FILES_MAX; f++) {
    char pth[64];
    lsPathHistoryFile(f, pth, sizeof(pth));
    if (!dev->io->file_exists(dev->io->ctx, pth)) break;
    latest = f;
  }
  dev->hist_file = latest;
}

static void loadArchiveBegin(LsStorage* dev) {
  lsArchiveInit(dev->archive);
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  const bool have = dev->io->file_exists(dev->io->ctx, LS_PATH_ARCHIVE_INDEX) &&
      dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr));
  if (have) {
    uint32_t cnt = 0;
    if (!archiveHeaderValid(hdr, &cnt) && !archiveHeaderValid(hdr + 16, &cnt)) cnt = LS_ARCHIVE_COUNT_RECOVER;
    if (cnt != LS_ARCHIVE_COUNT_RECOVER && cnt > LS_MAX_ARCHIVE_SPOOLS) cnt = LS_MAX_ARCHIVE_SPOOLS;
    dev->load_archive_count = cnt; dev->load_phase = 2; dev->load_piece = 0;
    return;
  }
  dev->load_archive_count = 0; dev->load_phase = 3; dev->load_piece = 0;
  dev->load_hist_off = 0; dev->load_hist_events = 0;
  loadHistoryFindLatest(dev);
}

static void loadStateStep(LsStorage* dev) {
  const LsIo* io = dev->io;
  char path[64];
  lsPathState(dev->load_slot, path, sizeof(path));
  uint8_t* buf = dev->load_buf;
  if (dev->load_piece == 0) {
    if (!io->file_read(io->ctx, path, 0, buf, LS_STATE_PIECE_BYTES)) { loadStateFail(dev); return; }
    if (lsGetU32(buf) != LS_STATE_MAGIC || buf[LS_ST_OFF_VERSION] != LS_FORMAT_VERSION) { loadStateFail(dev); return; }
    if (strncmp((const char*)buf + LS_ST_OFF_INV, dev->card_id, LS_INV_ID_CHARS) != 0) { loadStateFail(dev); return; }
    dev->load_stored_crc = lsGetU32(buf + LS_ST_OFF_CRC);
    dev->load_seq = lsGetU32(buf + LS_ST_OFF_SEQ);
    dev->load_base = lsGetU32(buf + LS_ST_OFF_BASE);
    if (!lsStateApplySlice(dev->store, 0, buf, LS_STATE_PIECE_BYTES)) { loadStateFail(dev); return; }
    dev->load_crc_acc = lsCrc32Begin();
    dev->load_piece = 1;
    return;
  }
  if (dev->load_piece < LS_STATE_PIECES) {
    const uint32_t off = (uint32_t)dev->load_piece * LS_STATE_PIECE_BYTES;
    uint32_t len = LS_STATE_BYTES - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    if (!io->file_read(io->ctx, path, off, buf, len) ||
        !lsStateApplySlice(dev->store, off, buf, len)) { loadStateFail(dev); return; }
    dev->load_crc_acc = lsCrc32Add(dev->load_crc_acc, buf, len);
    dev->load_piece++;
    return;
  }
  if (!io->file_read(io->ctx, path, 0, buf, LS_STATE_PIECE_BYTES)) { loadStateFail(dev); return; }
  uint32_t c = lsCrc32Add(dev->load_crc_acc, buf + LS_ST_OFF_CRC + 4u,
                          LS_STATE_PIECE_BYTES - LS_ST_OFF_CRC - 4u);
  c = lsCrc32Add(c, buf, LS_ST_OFF_CRC);
  if (lsCrc32End(c) != dev->load_stored_crc || lsGetU32(buf + LS_ST_OFF_CRC) != dev->load_stored_crc) {
    loadStateFail(dev);
    return;
  }
  dev->slot_valid[dev->load_slot] = 1;
  dev->slot_seq[dev->load_slot] = dev->load_seq;
  if (dev->load_seq > dev->last_stand_seq) dev->last_stand_seq = dev->load_seq;
  journalReplay(dev, dev->load_base);
  if (dev->load_base > dev->j.released_seq) dev->j.released_seq = dev->load_base;
  loadArchiveBegin(dev);
}

static void loadArchiveStep(LsStorage* dev) {
  const uint32_t payload = LS_MAX_ARCHIVE_SPOOLS * LS_ARCHIVE_INDEX_BYTES;
  const uint32_t chunks = (payload + LS_STATE_PIECE_BYTES - 1u) / LS_STATE_PIECE_BYTES;
  if (dev->load_piece < chunks) {
    const uint32_t off = (uint32_t)dev->load_piece * LS_STATE_PIECE_BYTES;
    uint32_t len = payload - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    if (dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, LS_ARCHIVE_INDEX_HEADER_BYTES + off,
                           dev->load_buf, len)) {
      memcpy((uint8_t*)&dev->archive->entries[0] + off, dev->load_buf, len);
    } else { lsArchiveInit(dev->archive); dev->load_archive_count = 0; }
    dev->load_piece++;
    return;
  }
  uint32_t count = dev->load_archive_count;
  if (count == LS_ARCHIVE_COUNT_RECOVER) {
    // Torn header (both copies invalid): recover the contiguous sealed prefix.
    uint32_t n = 0;
    for (; n < LS_MAX_ARCHIVE_SPOOLS; n++) {
      const LsArchiveIndexEntry& e = dev->archive->entries[n];
      if ((e.spool_id == 0 && e.ss_key[0] == '\0') || !lsArchiveIndexEntryValid(&e)) break;
    }
    count = n;
    uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
    archiveIndexHeader(hdr, count);
    (void)dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr));
  }
  dev->archive->count = count;
  dev->load_phase = 3;
  dev->load_piece = 0;
  dev->load_hist_off = 0;
  dev->load_hist_events = 0;
  loadHistoryFindLatest(dev);
}

static void loadHistoryFinish(LsStorage* dev) {
  dev->hist_used = dev->load_hist_events * LS_HISTORY_EVENT_BYTES;
  dev->loading = 0;
  dev->boot_status = LS_OK;
}

static void loadHistoryStep(LsStorage* dev) {
  char pth[64];
  lsPathHistoryFile(dev->hist_file, pth, sizeof(pth));
  const uint32_t off = dev->load_hist_off;
  if (off >= LS_HISTORY_FILE_BYTES ||
      !dev->io->file_read(dev->io->ctx, pth, off, dev->load_buf, LS_STATE_PIECE_BYTES)) {
    loadHistoryFinish(dev);
    return;
  }
  for (uint32_t i = 0; i + LS_HISTORY_EVENT_BYTES <= LS_STATE_PIECE_BYTES; i += LS_HISTORY_EVENT_BYTES) {
    LsHistoryEvent e;
    if (lsHistoryDecode(dev->load_buf + i, LS_HISTORY_EVENT_BYTES, e) != LS_OK) {
      loadHistoryFinish(dev);
      return;
    }
    dev->load_hist_events++;
  }
  dev->load_hist_off = off + LS_STATE_PIECE_BYTES;
  if (dev->load_hist_off >= LS_HISTORY_FILE_BYTES) loadHistoryFinish(dev);
}

static void loadStep(LsStorage* dev) {
  if (dev->load_phase == 1) { loadStateStep(dev); return; }
  if (dev->load_phase == 2) { loadArchiveStep(dev); return; }
  if (dev->load_phase == 3) { loadHistoryStep(dev); return; }
  dev->loading = 0;
}

bool lsStorageLoading(const LsStorage* dev) { return dev && dev->loading != 0; }

LsStatus lsStorageBoot(const LsIo* io, LsStore* store, LsArchiveIndex* archive,
                       const LsBootCfg& cfg, LsStorage* dev) {
  if (!io || !store || !archive || !dev) return LS_ERR_BAD_ARG;
  memset(dev, 0, sizeof(*dev));
  dev->io = io;
  dev->store = store;
  dev->archive = archive;
  dev->now_ms = cfg.now_ms;
  dev->dirty_since_ms = LS_DIRTY_UNSET;
  dev->hist_file = 1;
  dev->boot_status = LS_OK;
  if (!io->card_present) {
    journalScan(dev);
    dev->boot_status = LS_ERR_NO_CARD;  // LS-02: card missing, buffer untouched
    return LS_ERR_NO_CARD;
  }
  dev->has_inventory = lsStorageCardHasInventory(io) ? 1 : 0;
  if (!dev->has_inventory) {
    // A card without an inventory has no id to compare the journal against,
    // so a leftover journal is not flagged here as LS-08; the setup (P3)
    // erases the 16 sectors for the new inventory. A "card from another
    // scale / Erase" flow reaches the LS-07 question via the present branch.
    journalScan(dev);
    dev->boot_status = LS_ERR_NO_STAND;
    return LS_ERR_NO_STAND;
  }
  // Read the head of both stands first: format version and inventory id.
  int best_hdr = -1;
  for (uint8_t slot = 0; slot < 2; slot++) {
    char path[64];
    lsPathState(slot, path, sizeof(path));
    if (!io->file_exists(io->ctx, path)) continue;
    uint8_t hdr[LS_ST_DATA];
    if (!io->file_read(io->ctx, path, 0, hdr, sizeof(hdr))) continue;
    if (lsGetU32(hdr + LS_ST_OFF_MAGIC) != LS_STATE_MAGIC) continue;
    const uint8_t ver = hdr[LS_ST_OFF_VERSION];
    if (ver > LS_FORMAT_VERSION) {
      dev->boot_status = LS_ERR_FORMAT_NEWER;  // LS-12: card not written
      return LS_ERR_FORMAT_NEWER;
    }
    if (ver != LS_FORMAT_VERSION) continue;
    dev->slot_hdr_ok[slot] = 1;
    dev->slot_seq[slot] = lsGetU32(hdr + LS_ST_OFF_SEQ);
    memcpy(dev->slot_id[slot], hdr + LS_ST_OFF_INV, LS_INV_ID_CHARS);
    dev->slot_id[slot][LS_INV_ID_CHARS] = '\0';
    if (best_hdr < 0 || dev->slot_seq[slot] > dev->slot_seq[best_hdr]) best_hdr = slot;
  }
  if (best_hdr < 0) {
    dev->boot_status = LS_ERR_NO_STAND;  // LS-06: neither A nor B valid
    return LS_ERR_NO_STAND;
  }
  memcpy(dev->card_id, dev->slot_id[best_hdr], sizeof(dev->card_id));
  readInfoHint(dev);
  journalScan(dev);
  const char* want = cfg.expected_inventory_id;
  if (!want || !want[0] || strncmp(want, dev->card_id, LS_INV_ID_CHARS) != 0) {
    dev->boot_status = LS_ERR_FOREIGN;  // LS-07: card carries another inventory
    return LS_ERR_FOREIGN;
  }
  dev->load_fallback = 0;
  loadStartSlot(dev, (uint8_t)best_hdr);
  dev->loading = 1;
  return LS_OK;
}

// ------------------------------------------------------------
//  State writer (A/B, 4 KB pieces, head piece last)
// ------------------------------------------------------------

static bool beginStateWrite(LsStorage* dev, bool import_mode) {
  if (dev->wr_phase != LS_WR_IDLE) return false;
  LsStore* src = import_mode ? dev->import_store : dev->store;
  if (!src) return false;
  int target;
  if (dev->slot_valid[0] && dev->slot_valid[1]) {
    target = dev->slot_seq[0] <= dev->slot_seq[1] ? 0 : 1;
  } else if (dev->slot_valid[0]) {
    target = 1;
  } else if (dev->slot_valid[1]) {
    target = 0;
  } else {
    target = 0;
  }
  dev->wr_slot = (uint8_t)target;
  dev->wr_import = import_mode ? 1 : 0;
  dev->wr_seq = src->seq;
  dev->wr_base = import_mode ? src->seq : dev->j.last_seq;
  dev->wr_complete = src->marks_complete_from;
  dev->wr_spool_max = src->spool_number_max;
  dev->wr_marks_head = src->marks_head;
  dev->wr_marks_count = src->marks_count;
  src->buffer_base_seq = dev->wr_base;
  dev->wr_piece = 1;
  dev->wr_vpiece = 0;
  dev->wr_crc_acc = lsCrc32Begin();
  dev->wr_vcrc_acc = 0;
  dev->wr_phase = LS_WR_DATA;
  return true;
}

static void writeFail(LsStorage* dev) {
  dev->slot_valid[dev->wr_slot] = 0;
  dev->slot_seq[dev->wr_slot] = 0;
  dev->wr_failures++;
  if (dev->wr_failures >= LS_STATE_WRITE_RETRIES) dev->card_failed = 1;
  dev->wr_phase = LS_WR_IDLE;
  dev->wr_import = 0;
  dev->import_store = nullptr;
  dev->dirty_since_ms = LS_DIRTY_UNSET;
}

static void writeSucceed(LsStorage* dev) {
  dev->slot_valid[dev->wr_slot] = 1;
  dev->slot_seq[dev->wr_slot] = dev->wr_seq;
  if (dev->wr_seq > dev->last_stand_seq) dev->last_stand_seq = dev->wr_seq;
  lsStorageJournalRelease(dev, dev->wr_base);
  if (dev->wr_import && dev->import_store) {
    dev->store = dev->import_store;
    dev->import_store = nullptr;
    memcpy(dev->card_id, dev->store->inventory_id, LS_INV_ID_CHARS);
    dev->card_id[LS_INV_ID_CHARS] = '\0';
  }
  dev->wr_import = 0;
  dev->wr_phase = LS_WR_IDLE;
  dev->dirty_since_ms = LS_DIRTY_UNSET;
  dev->force_write = 0;
  (void)lsStorageWriteInfo(dev);
}

static void writeStep(LsStorage* dev) {
  const LsIo* io = dev->io;
  LsStore* src = dev->wr_import ? dev->import_store : dev->store;
  if (!src) { writeFail(dev); return; }
  char path[64];
  lsPathState(dev->wr_slot, path, sizeof(path));
  uint8_t* buf = dev->load_buf;
  if (dev->wr_phase == LS_WR_DATA) {
    if (dev->wr_piece >= LS_STATE_PIECES) { dev->wr_phase = LS_WR_HEAD; return; }
    const uint32_t off = (uint32_t)dev->wr_piece * LS_STATE_PIECE_BYTES;
    uint32_t len = LS_STATE_BYTES - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    if (!lsStateFillSlice(src, off, buf, len)) { writeFail(dev); return; }
    dev->wr_crc_acc = lsCrc32Add(dev->wr_crc_acc, buf, len);
    if (!io->file_write(io->ctx, path, off, buf, len)) { writeFail(dev); return; }
    dev->wr_piece++;
    if (dev->wr_piece >= LS_STATE_PIECES) dev->wr_phase = LS_WR_HEAD;
    return;
  }
  if (dev->wr_phase == LS_WR_HEAD) {
    if (!lsStateFillSlice(src, 0, buf, LS_STATE_PIECE_BYTES)) { writeFail(dev); return; }
    // Changes may have arrived while the stand was being written (C-11). The
    // whole mutable head keeps the numbers from before the start: entries
    // newer than these are still in the journal and are applied again on boot.
    // The live store would otherwise make the verify below fail on its own
    // head, and the marks header could disagree with the marks piece.
    lsPutU32(buf + LS_ST_OFF_SEQ, dev->wr_seq);
    lsPutU32(buf + LS_ST_OFF_BASE, dev->wr_base);
    lsPutU32(buf + LS_ST_OFF_COMPLETE, dev->wr_complete);
    lsPutU16(buf + LS_ST_OFF_HEAD, dev->wr_marks_head);
    lsPutU16(buf + LS_ST_OFF_COUNT, dev->wr_marks_count);
    lsPutU32(buf + LS_ST_OFF_SPOOLMAX, dev->wr_spool_max);
    uint32_t c = lsCrc32Add(dev->wr_crc_acc, buf + LS_ST_OFF_CRC + 4u,
                            LS_STATE_PIECE_BYTES - LS_ST_OFF_CRC - 4u);
    c = lsCrc32Add(c, buf, LS_ST_OFF_CRC);
    lsPutU32(buf + LS_ST_OFF_CRC, lsCrc32End(c));
    if (!io->file_write(io->ctx, path, 0, buf, LS_STATE_PIECE_BYTES)) { writeFail(dev); return; }
    dev->wr_phase = LS_WR_VERIFY;
    dev->wr_vpiece = 1;
    dev->wr_vcrc_acc = lsCrc32Begin();
    return;
  }
  if (dev->wr_phase == LS_WR_VERIFY) {
    if (dev->wr_vpiece < LS_STATE_PIECES) {
      const uint32_t off = (uint32_t)dev->wr_vpiece * LS_STATE_PIECE_BYTES;
      uint32_t len = LS_STATE_BYTES - off;
      if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
      if (!io->file_read(io->ctx, path, off, buf, len)) { writeFail(dev); return; }
      dev->wr_vcrc_acc = lsCrc32Add(dev->wr_vcrc_acc, buf, len);
      dev->wr_vpiece++;
      return;
    }
    if (!io->file_read(io->ctx, path, 0, buf, LS_STATE_PIECE_BYTES)) { writeFail(dev); return; }
    uint32_t c = lsCrc32Add(dev->wr_vcrc_acc, buf + LS_ST_OFF_CRC + 4u,
                            LS_STATE_PIECE_BYTES - LS_ST_OFF_CRC - 4u);
    c = lsCrc32Add(c, buf, LS_ST_OFF_CRC);
    const uint32_t calc = lsCrc32End(c);
    const uint32_t stored = lsGetU32(buf + LS_ST_OFF_CRC);
    const bool hdr_ok = lsGetU32(buf) == LS_STATE_MAGIC &&
                        buf[LS_ST_OFF_VERSION] == LS_FORMAT_VERSION &&
                        strncmp((const char*)buf + LS_ST_OFF_INV, src->inventory_id, LS_INV_ID_CHARS) == 0 &&
                        lsGetU32(buf + LS_ST_OFF_SEQ) == dev->wr_seq &&
                        lsGetU32(buf + LS_ST_OFF_BASE) == dev->wr_base;
    if (calc != stored || !hdr_ok) { writeFail(dev); return; }
    writeSucceed(dev);
  }
}

bool lsStorageImportBegin(LsStorage* dev, LsStore* new_store) {
  if (!dev || !new_store || dev->loading || dev->wr_phase != LS_WR_IDLE) return false;
  uint32_t high = 0;
  if (dev->j.last_seq > high) high = dev->j.last_seq;
  if (dev->store && dev->store->seq > high) high = dev->store->seq;
  for (uint8_t s = 0; s < 2; s++) {
    if (dev->slot_valid[s] && dev->slot_seq[s] > high) high = dev->slot_seq[s];
  }
  if (new_store->seq <= high) new_store->seq = high + 1u;
  new_store->marks_complete_from = new_store->seq;  // floor jumps: full_resync_required
  new_store->buffer_base_seq = new_store->seq;
  dev->import_store = new_store;
  if (!beginStateWrite(dev, true)) { dev->import_store = nullptr; return false; }
  return true;
}

bool lsStorageImportPending(const LsStorage* dev) { return dev && dev->wr_import != 0; }

void lsStorageStep(LsStorage* dev, bool calm, uint32_t now_ms, bool busy) {
  if (!dev || !dev->io) return;
  dev->now_ms = now_ms;
  if (dev->loading) { loadStep(dev); return; }
  if (dev->boot_status != LS_OK) return;
  if (dev->wr_phase != LS_WR_IDLE) {
    // A tag on the reader or a load on the scale interrupts the write; so
    // does a moment that is not calm until the 5 minute deadline (C-11).
    if (busy && !dev->wr_import) return;
    const uint32_t age = dev->dirty_since_ms == LS_DIRTY_UNSET ? 0 : now_ms - dev->dirty_since_ms;
    if (!dev->wr_import && !calm && age < LS_STAND_MAX_AGE_MS) return;
    // Keep the next journal sector ready while a stand is being written:
    // changes continue to arrive during the write. One erase takes a whole
    // pass; the 4 KB piece goes in the next pass, never both together.
    if (!dev->j.next_ready &&
        (!dev->j.started || dev->j.write_off > LS_FLASH_SECTOR_HEADER_BYTES)) {
      // A successful erase takes the pass; if the next sector cannot be
      // released yet (the current stand is not verified), keep making
      // progress on the stand instead of retrying the erase forever.
      if (lsStorageJournalPrepare(dev)) return;
    }
    writeStep(dev);  // exactly one 4 KB piece per pass (C-02, task 2)
    return;
  }
  if (dev->card_failed) return;
  if (calm && !dev->j.next_ready) (void)lsStorageJournalPrepare(dev);
  const bool dirty = dev->force_write || (dev->store && dev->store->seq > dev->last_stand_seq);
  if (!dirty) { dev->dirty_since_ms = LS_DIRTY_UNSET; return; }
  if (dev->dirty_since_ms == LS_DIRTY_UNSET) dev->dirty_since_ms = now_ms;
  const uint32_t age = now_ms - dev->dirty_since_ms;
  // Never start a stand write while a tag or load holds it paused: that would
  // leave wr_phase non-idle forever (deep sleep waits for it).
  if (!busy && (calm || age >= LS_STAND_MAX_AGE_MS)) (void)beginStateWrite(dev, false);
}

// ------------------------------------------------------------
//  Setup, comments, archive files, history
// ------------------------------------------------------------

static LsStatus ensureCardFile(const LsIo* io, const char* path, uint32_t size) {
  if (io->file_exists(io->ctx, path)) {
    uint32_t got = 0;
    if (!io->file_size(io->ctx, path, &got) || got != size) return LS_ERR_CARD_BAD;
    return LS_OK;
  }
  if (!io->file_create(io->ctx, path, size)) return LS_ERR_CARD_BAD;
  return LS_OK;
}

LsStatus lsStorageSetup(const LsIo* io, LsStore* store, LsArchiveIndex* archive,
                        uint64_t random_bits, LsStorage* dev) {
  if (!io || !store || !archive || !dev) return LS_ERR_BAD_ARG;
  if (!io->card_present) return LS_ERR_NO_CARD;
  memset(dev, 0, sizeof(*dev));
  dev->io = io;
  dev->store = store;
  dev->archive = archive;
  dev->dirty_since_ms = LS_DIRTY_UNSET;
  dev->hist_file = 1;
  const char* dirs[] = { LS_PATH_ROOT, LS_PATH_INV, "/spoolmanscale/inventory/a",
                         "/spoolmanscale/inventory/b", "/spoolmanscale/export",
                         "/spoolmanscale/catalog" };
  for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); i++) {
    if (!io->dir_ensure(io->ctx, dirs[i])) return LS_ERR_CARD_BAD;
  }
  static const struct { const char* path; uint32_t size; } files[] = {
    { LS_PATH_INFO, LS_INFO_FILE_BYTES },
    { LS_PATH_README, LS_README_FILE_BYTES },
    { LS_PATH_STATE_A, LS_STATE_FILE_BYTES },
    { LS_PATH_STATE_B, LS_STATE_FILE_BYTES },
    { LS_PATH_ARCHIVE, LS_ARCHIVE_FILE_BYTES },
    { LS_PATH_ARCHIVE_INDEX, LS_ARCHIVE_INDEX_FILE_BYTES },
    { LS_PATH_COMMENTS, LS_COMMENTS_FILE_BYTES },
    { LS_PATH_HISTORY_1, LS_HISTORY_FILE_BYTES },
    { LS_PATH_CATALOG_A, LS_CATALOG_FILE_BYTES },
    { LS_PATH_CATALOG_B, LS_CATALOG_FILE_BYTES },
  };
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    LsStatus st = ensureCardFile(io, files[i].path, files[i].size);
    if (st != LS_OK) return st;
  }
  for (uint32_t s = 1; s <= LS_EXPORT_SLOTS; s++) {
    char pth[64];
    lsPathExportSlot(s, pth, sizeof(pth));
    LsStatus st = ensureCardFile(io, pth, LS_EXPORT_SLOT_BYTES);
    if (st != LS_OK) return st;
  }
  // Fresh journal for the new inventory: clear the 16 sectors once.
  for (uint32_t s = 0; s < LS_FLASH_SECTORS; s++) {
    if (!io->flash_erase(io->ctx, s)) return LS_ERR_CARD_BAD;
  }
  char id[LS_KEY_CHARS + 1u];
  lsKeyMake(random_bits, id);
  lsStoreInit(store, id, 0);
  lsArchiveInit(archive);
  snprintf(dev->card_id, sizeof(dev->card_id), "%s", id);
  dev->has_inventory = 1;
  dev->boot_status = LS_OK;
  dev->slot_valid[0] = dev->slot_valid[1] = 0;
  dev->slot_seq[0] = dev->slot_seq[1] = 0;
  dev->force_write = 1;
  dev->j.started = 0;
  dev->j.write_sector = 0;
  dev->j.write_off = LS_FLASH_SECTOR_HEADER_BYTES;
  dev->j.next_sector_seq = 1;
  dev->j.released_seq = 0;
  dev->j.last_seq = 0;
  dev->j.next_ready = 0;
  // A new inventory must not inherit the stands, archive index, comments or
  // history of the previous one: an old stand with a higher seq would win the
  // boot check and answer LS-07 (foreign inventory).
  uint8_t zero[LS_ST_DATA] = {0};
  char spth[64];
  lsPathState(0, spth, sizeof(spth));
  if (!io->file_write(io->ctx, spth, 0, zero, sizeof(zero))) return LS_ERR_CARD_BAD;
  lsPathState(1, spth, sizeof(spth));
  if (!io->file_write(io->ctx, spth, 0, zero, sizeof(zero))) return LS_ERR_CARD_BAD;
  if (lsStorageArchiveReset(dev) != LS_OK) return LS_ERR_CARD_BAD;
  memset(dev->load_buf, 0, LS_MAX_COMMENT_BYTES);
  for (uint32_t slot = 0; slot < LS_MAX_ACTIVE_SPOOLS; slot++) {
    if (!io->file_write(io->ctx, LS_PATH_COMMENTS, slot * LS_MAX_COMMENT_BYTES,
                        dev->load_buf, LS_MAX_COMMENT_BYTES))
      return LS_ERR_CARD_BAD;
  }
  // File 1 stays and is cleared in full; rolled-over files 2..999 of the
  // previous inventory are removed so loadHistoryFindLatest() starts at 1.
  for (uint32_t off = 0; off < LS_HISTORY_FILE_BYTES; off += LS_STATE_PIECE_BYTES) {
    if (!io->file_write(io->ctx, LS_PATH_HISTORY_1, off, dev->load_buf, LS_STATE_PIECE_BYTES))
      return LS_ERR_CARD_BAD;
  }
  for (uint32_t f = 2; f <= LS_HISTORY_FILES_MAX; f++) {
    char hp[64];
    lsPathHistoryFile(f, hp, sizeof(hp));
    if (!io->file_exists(io->ctx, hp)) break;
    if (!io->file_remove || !io->file_remove(io->ctx, hp)) return LS_ERR_CARD_BAD;
  }
  // README.txt and info.json are written before the first stand is verified;
  // a power cut during setup leaves a marker without a valid stand (boot then
  // answers LS-06). Setup is one explicit, repeatable step (P3), so this only
  // matters for the device test flow.
  if (!writeReadme(dev)) return LS_ERR_CARD_BAD;
  (void)lsStorageWriteInfo(dev);
  return LS_OK;
}

LsStatus lsStorageCommentWrite(LsStorage* dev, uint32_t slot, const char* text) {
  if (!dev || !dev->io || slot >= LS_MAX_ACTIVE_SPOOLS || !text) return LS_ERR_BAD_ARG;
  if (!lsCommentValid(text)) return LS_ERR_COMMENT;
  memset(dev->load_buf, 0, LS_MAX_COMMENT_BYTES);
  const size_t n = strlen(text);
  if (n > LS_MAX_COMMENT_BYTES) return LS_ERR_COMMENT;
  memcpy(dev->load_buf, text, n);
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_COMMENTS, slot * LS_MAX_COMMENT_BYTES,
                           dev->load_buf, LS_MAX_COMMENT_BYTES))
    return LS_ERR_IO;
  return LS_OK;
}

LsStatus lsStorageCommentRead(LsStorage* dev, uint32_t slot, char* out, size_t out_size) {
  if (!dev || !dev->io || slot >= LS_MAX_ACTIVE_SPOOLS || !out || out_size == 0) return LS_ERR_BAD_ARG;
  out[0] = '\0';
  if (!dev->io->file_read(dev->io->ctx, LS_PATH_COMMENTS, slot * LS_MAX_COMMENT_BYTES,
                          dev->load_buf, LS_MAX_COMMENT_BYTES))
    return LS_ERR_IO;
  memcpy(out, dev->load_buf, out_size - 1 < LS_MAX_COMMENT_BYTES ? out_size - 1 : LS_MAX_COMMENT_BYTES);
  out[out_size - 1 < LS_MAX_COMMENT_BYTES ? out_size - 1 : LS_MAX_COMMENT_BYTES] = '\0';
  return LS_OK;
}

static void archiveHeaderCopy(uint8_t* h, uint32_t count) {
  memset(h, 0, 16);
  lsPutU32(h, LS_ARCHIVE_INDEX_MAGIC); h[4] = LS_FORMAT_VERSION;
  lsPutU32(h + 8, count); lsPutU32(h + 12, lsCrc32(h, 12));
}

static void archiveIndexHeader(uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES], uint32_t count) {
  memset(hdr, 0, LS_ARCHIVE_INDEX_HEADER_BYTES);
  archiveHeaderCopy(hdr, count); archiveHeaderCopy(hdr + 16, count);
}

static bool archiveHeaderValid(const uint8_t* h, uint32_t* count) {
  if (lsGetU32(h) != LS_ARCHIVE_INDEX_MAGIC || h[4] != LS_FORMAT_VERSION ||
      lsGetU32(h + 12) != lsCrc32(h, 12)) return false;
  *count = lsGetU32(h + 8); return true;
}

// Shared by the single add and the batch add: validate, encode, write the
// record into archive.bin and update the in-memory index. Does not touch the
// index file.
static LsStatus archiveAddRecord(LsStorage* dev, const LsSpoolRec& spool,
                                 const LsFilamentRec& fil, const LsVendorRec& ven) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  if (a->count >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_ARCHIVE_FULL;  // LS-18
  if (lsArchiveFindByNumber(a, spool.id) >= 0 || lsArchiveKeyTaken(a, spool.ss_key))
    return LS_ERR_DUPLICATE;
  uint8_t rec[LS_ARCHIVE_RECORD_BYTES];
  if (lsArchiveRecordEncode(spool, fil, ven, rec, sizeof(rec)) != LS_ARCHIVE_RECORD_BYTES)
    return LS_ERR_BAD_ARG;
  const uint32_t slot = a->count;
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE, slot * LS_ARCHIVE_RECORD_BYTES,
                           rec, LS_ARCHIVE_RECORD_BYTES))
    return LS_ERR_IO;
  const LsStatus st = lsArchiveIndexAdd(a, spool);
  if (st != LS_OK) return st;
  return LS_OK;
}

LsStatus lsStorageArchiveAdd(LsStorage* dev, const LsSpoolRec& spool,
                             const LsFilamentRec& fil, const LsVendorRec& ven) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  if (a->count >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_ARCHIVE_FULL;  // LS-18
  if (lsArchiveFindByNumber(a, spool.id) >= 0 || lsArchiveKeyTaken(a, spool.ss_key))
    return LS_ERR_DUPLICATE;
  uint8_t rec[LS_ARCHIVE_RECORD_BYTES];
  if (lsArchiveRecordEncode(spool, fil, ven, rec, sizeof(rec)) != LS_ARCHIVE_RECORD_BYTES)
    return LS_ERR_BAD_ARG;
  const uint32_t slot = a->count;
  // Record first, then the index entry, then the header (count) as commit
  // point. A cut before the header leaves the old count and ignores the new
  // entry; the archive file slot is reused by the next add.
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE, slot * LS_ARCHIVE_RECORD_BYTES,
                           rec, LS_ARCHIVE_RECORD_BYTES))
    return LS_ERR_IO;
  const LsStatus st = lsArchiveIndexAdd(a, spool);
  if (st != LS_OK) return st;
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX,
                           LS_ARCHIVE_INDEX_HEADER_BYTES + slot * LS_ARCHIVE_INDEX_BYTES,
                           (const uint8_t*)&a->entries[slot], LS_ARCHIVE_INDEX_BYTES)) {
    a->count = slot;
    return LS_ERR_IO;
  }
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, a->count);
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr))) {
    a->count = slot;
    memset(&a->entries[slot], 0, sizeof(a->entries[slot]));
    return LS_ERR_IO;
  }
  return LS_OK;
}

LsStatus lsStorageArchiveBatchAdd(LsStorage* dev, const LsSpoolRec& spool,
                                  const LsFilamentRec& fil, const LsVendorRec& ven) {
  return archiveAddRecord(dev, spool, fil, ven);
}

LsStatus lsStorageArchiveBatchCommit(LsStorage* dev) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  // Entries are contiguous in memory and on disk (asserted in local_store.h):
  // one write, then the header as the commit point.
  if (a->count > 0 &&
      !dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX,
                           LS_ARCHIVE_INDEX_HEADER_BYTES,
                           (const uint8_t*)a->entries,
                           a->count * LS_ARCHIVE_INDEX_BYTES))
    return LS_ERR_IO;
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, a->count);
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr)))
    return LS_ERR_IO;
  return LS_OK;
}

LsStatus lsStorageArchiveRead(const LsStorage* dev, uint32_t slot, LsSpoolRec& spool,
                              LsFilamentRec& fil, LsVendorRec& ven) {
  if (!dev || !dev->io || slot >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_BAD_ARG;
  uint8_t rec[LS_ARCHIVE_RECORD_BYTES];
  if (!dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE, slot * LS_ARCHIVE_RECORD_BYTES,
                          rec, LS_ARCHIVE_RECORD_BYTES))
    return LS_ERR_IO;
  return lsArchiveRecordDecode(rec, sizeof(rec), spool, fil, ven);
}

LsStatus lsStorageArchiveReset(LsStorage* dev) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  lsArchiveInit(dev->archive);
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, 0);
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr)))
    return LS_ERR_IO;
  // Clear the old entries too: otherwise a later torn header could recover
  // entries of a previous inventory.
  memset(dev->load_buf, 0, LS_STATE_PIECE_BYTES);
  const uint32_t payload = LS_MAX_ARCHIVE_SPOOLS * LS_ARCHIVE_INDEX_BYTES;
  for (uint32_t off = 0; off < payload; off += LS_STATE_PIECE_BYTES) {
    uint32_t len = payload - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, LS_ARCHIVE_INDEX_HEADER_BYTES + off,
                             dev->load_buf, len)) return LS_ERR_IO;
  }
  return LS_OK;
}

LsStatus lsStorageArchiveRemove(LsStorage* dev, uint32_t slot) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  if (slot >= a->count) return LS_ERR_BAD_ARG;
  const uint32_t last = a->count - 1;
  if (slot != last) {
    // Swap with the last entry: record, then index slot, then the header
    // count as commit point. A cut after the record or index write leaves the
    // old count with a torn/duplicate entry; reconcile repairs it on boot
    // using the entry CRC (or the newer active spool / deletion mark).
    uint8_t rec[LS_ARCHIVE_RECORD_BYTES];
    if (!dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE, last * LS_ARCHIVE_RECORD_BYTES,
                            rec, LS_ARCHIVE_RECORD_BYTES))
      return LS_ERR_IO;
    if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE, slot * LS_ARCHIVE_RECORD_BYTES,
                             rec, LS_ARCHIVE_RECORD_BYTES))
      return LS_ERR_IO;
    if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX,
                             LS_ARCHIVE_INDEX_HEADER_BYTES + slot * LS_ARCHIVE_INDEX_BYTES,
                             (const uint8_t*)&a->entries[last], LS_ARCHIVE_INDEX_BYTES))
      return LS_ERR_IO;
    a->entries[slot] = a->entries[last];
  }
  a->count = last;
  memset(&a->entries[last], 0, sizeof(a->entries[last]));
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, a->count);
  if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr)))
    return LS_ERR_IO;
  return LS_OK;
}

bool lsStorageHistoryAppend(LsStorage* dev, const LsHistoryEvent& e) {
  if (!dev || !dev->io) return false;
  if (dev->hist_used + LS_HISTORY_EVENT_BYTES > LS_HISTORY_FILE_BYTES) return false;
  char pth[64];
  lsPathHistoryFile(dev->hist_file, pth, sizeof(pth));
  uint8_t w[LS_HISTORY_EVENT_BYTES], r[LS_HISTORY_EVENT_BYTES];
  lsHistoryEncode(e, w);
  if (!dev->io->file_write(dev->io->ctx, pth, dev->hist_used, w, sizeof(w))) return false;
  if (!dev->io->file_read(dev->io->ctx, pth, dev->hist_used, r, sizeof(r))) return false;
  if (memcmp(w, r, sizeof(w)) != 0) return false;
  dev->hist_used += LS_HISTORY_EVENT_BYTES;
  return true;
}

bool lsStorageHistoryRollover(LsStorage* dev) {
  if (!dev || !dev->io) return false;
  if (dev->hist_file >= LS_HISTORY_FILES_MAX) return false;
  const uint32_t next = dev->hist_file + 1u;
  char pth[64];
  lsPathHistoryFile(next, pth, sizeof(pth));
  if (!dev->io->file_exists(dev->io->ctx, pth)) {
    if (!dev->io->file_create(dev->io->ctx, pth, LS_HISTORY_FILE_BYTES)) return false;
  }
  dev->hist_file = next;
  dev->hist_used = 0;
  return true;
}

uint32_t lsStorageHistoryUsed(const LsStorage* dev) { return dev ? dev->hist_used : 0; }
