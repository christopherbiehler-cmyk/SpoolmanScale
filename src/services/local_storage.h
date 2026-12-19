#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_store.h"

// ============================================================
//  LOCAL STORAGE: FLASH JOURNAL AND CARD FILES (P2)
//
//  Pure logic on top of a small I/O interface (LsIo): flash reads,
//  writes and sector erases in the 64 KB journal region, plus fixed
//  size files on the card opened in "r+" mode. The device glue
//  implements LsIo with esp_partition and Arduino SD; the host tests
//  implement it with RAM and cut power before any write step.
//
//  Journal (N-03): appends take one flash write under the caller's
//  lock. The next sector is erased and its header written ahead of
//  time in a calm loop pass (lsStorageJournalPrepare), one erase per
//  call. Without a prepared next sector the journal answers full.
//
//  State A/B (N-02): 512 KB files, written in 4 KB pieces from the
//  store, the head piece (offset 0) last. Verify reads the file back
//  piece by piece and compares the CRC; only then the journal is
//  released. A verify mismatch falls back to the other stand.
//
//  Import (N-03): a new store is written directly into the older
//  slot, verified, then swapped in; seq continues above the highest
//  number and the deletion mark floor jumps.
// ============================================================

#define LS_STATE_FILE_BYTES             (512u * 1024u)
#define LS_ARCHIVE_FILE_BYTES           (LS_ARCHIVE_RECORD_BYTES * LS_MAX_ARCHIVE_SPOOLS)
#define LS_ARCHIVE_INDEX_HEADER_BYTES   64u
#define LS_ARCHIVE_INDEX_FILE_BYTES     (LS_ARCHIVE_INDEX_HEADER_BYTES + LS_ARCHIVE_INDEX_BYTES * LS_MAX_ARCHIVE_SPOOLS)
#define LS_COMMENTS_FILE_BYTES          (LS_MAX_COMMENT_BYTES * LS_MAX_ACTIVE_SPOOLS)
#define LS_FILAMENT_COMMENTS_FILE_BYTES (LS_MAX_COMMENT_BYTES * LS_MAX_FILAMENTS)
#define LS_VENDOR_COMMENTS_FILE_BYTES   (LS_MAX_COMMENT_BYTES * LS_MAX_VENDORS)
#define LS_VENDOR_COLD_FILE_BYTES       (LS_VENDOR_COLD_SLOT * LS_MAX_VENDORS)
#define LS_FILAMENT_COLD_FILE_BYTES     (LS_FILAMENT_COLD_SLOT * LS_MAX_FILAMENTS)
#define LS_SPOOL_COLD_FILE_BYTES        (LS_SPOOL_COLD_SLOT * LS_MAX_ACTIVE_SPOOLS)
#define LS_HISTORY_FILE_BYTES           (1024u * 1024u)
#define LS_HISTORY_FILE_EVENTS          (LS_HISTORY_FILE_BYTES / LS_HISTORY_EVENT_BYTES)
#define LS_EXPORT_SLOT_BYTES            (4u * 1024u * 1024u)
#define LS_EXPORT_SLOTS                 7u
#define LS_CATALOG_FILE_BYTES           (2u * 1024u * 1024u)
#define LS_INFO_FILE_BYTES              512u
#define LS_README_FILE_BYTES            1024u

#define LS_QUIET_MS                     10000u
#define LS_STAND_MAX_AGE_MS             300000u
#define LS_STATE_WRITE_RETRIES          3u

#define LS_PATH_ROOT                    "/spoolmanscale"
#define LS_PATH_INV                     "/spoolmanscale/inventory"
#define LS_PATH_STATE_A                 "/spoolmanscale/inventory/a/state.bin"
#define LS_PATH_STATE_B                 "/spoolmanscale/inventory/b/state.bin"
#define LS_PATH_INFO                    "/spoolmanscale/inventory/info.json"
#define LS_PATH_ARCHIVE                 "/spoolmanscale/inventory/archive.bin"
#define LS_PATH_ARCHIVE_INDEX           "/spoolmanscale/inventory/archive_index.bin"
#define LS_PATH_ARCHIVE_NEW             "/spoolmanscale/inventory/archive.new"
#define LS_PATH_ARCHIVE_INDEX_NEW       "/spoolmanscale/inventory/archive_index.new"
#define LS_PATH_COMMENTS                "/spoolmanscale/inventory/comments.bin"
#define LS_PATH_COMMENTS_NEW            "/spoolmanscale/inventory/comments.new"
#define LS_PATH_FILAMENT_COMMENTS       "/spoolmanscale/inventory/filament_comments.bin"
#define LS_PATH_FILAMENT_COMMENTS_NEW   "/spoolmanscale/inventory/filament_comments.new"
#define LS_PATH_VENDOR_COMMENTS         "/spoolmanscale/inventory/vendor_comments.bin"
#define LS_PATH_VENDOR_COMMENTS_NEW     "/spoolmanscale/inventory/vendor_comments.new"
#define LS_PATH_VENDOR_COLD             "/spoolmanscale/inventory/vendor_cold.bin"
#define LS_PATH_VENDOR_COLD_NEW         "/spoolmanscale/inventory/vendor_cold.new"
#define LS_PATH_FILAMENT_COLD           "/spoolmanscale/inventory/filament_cold.bin"
#define LS_PATH_FILAMENT_COLD_NEW       "/spoolmanscale/inventory/filament_cold.new"
#define LS_PATH_SPOOL_COLD              "/spoolmanscale/inventory/spool_cold.bin"
#define LS_PATH_SPOOL_COLD_NEW          "/spoolmanscale/inventory/spool_cold.new"
#define LS_PATH_HISTORY_1               "/spoolmanscale/inventory/history_0001.bin"
#define LS_PATH_README                  "/spoolmanscale/README.txt"
#define LS_PATH_CATALOG_A               "/spoolmanscale/catalog/spoolmandb_a.bin"
#define LS_PATH_CATALOG_B               "/spoolmanscale/catalog/spoolmandb_b.bin"
#define LS_IMPORT_TMP_PATH              "/spoolmanscale/import.tmp"

#define LS_ARCHIVE_INDEX_MAGIC          0x31495841u  // "AXI1"
#define LS_HISTORY_FILES_MAX            999u

struct LsIo {
  void* ctx;
  bool (*flash_read)(void* ctx, uint32_t off, uint8_t* buf, uint32_t len);
  bool (*flash_write)(void* ctx, uint32_t off, const uint8_t* buf, uint32_t len);
  bool (*flash_erase)(void* ctx, uint32_t sector);
  bool (*dir_ensure)(void* ctx, const char* path);
  bool (*file_exists)(void* ctx, const char* path);
  bool (*file_create)(void* ctx, const char* path, uint32_t size);
  bool (*file_size)(void* ctx, const char* path, uint32_t* out);
  bool (*file_read)(void* ctx, const char* path, uint32_t off, uint8_t* buf, uint32_t len);
  bool (*file_write)(void* ctx, const char* path, uint32_t off, const uint8_t* buf, uint32_t len);
  bool (*file_remove)(void* ctx, const char* path);
  bool card_present;
  bool (*file_rename)(void* ctx, const char* from, const char* to);
};

struct LsBootCfg {
  const char* expected_inventory_id;  // NVS id of this scale's inventory; empty/none -> foreign
  uint32_t now_ms;
};

struct LsJournal {
  uint32_t write_sector;
  uint32_t write_off;
  uint32_t next_sector_seq;
  uint32_t released_seq;
  uint32_t last_seq;
  uint8_t started;
  uint8_t next_ready;
  uint32_t next_ready_sector;
};

enum LsWritePhase : uint8_t {
  LS_WR_IDLE = 0,
  LS_WR_DATA,
  LS_WR_HEAD,
  LS_WR_VERIFY,
};

struct LsStorage {
  const LsIo* io;
  LsStore* store;
  LsArchiveIndex* archive;

  // Boot / background loading.
  uint8_t loading;          // 1 while loading (callers answer 503 LS-20)
  uint8_t load_phase;       // 1 state pieces, 2 archive index, 3 history scan
  uint8_t load_slot;
  uint8_t load_fallback;
  uint8_t load_piece;
  uint8_t slot_hdr_ok[2];
  char slot_id[2][LS_INV_ID_CHARS + 1u];
  uint8_t load_buf[LS_STATE_PIECE_BYTES];
  uint32_t load_crc_acc;
  uint32_t load_stored_crc;
  uint32_t load_base;
  uint32_t load_seq;
  uint32_t load_archive_count;
  uint32_t load_hist_off;
  uint32_t load_hist_events;

  // Slot state of the two stands.
  uint8_t slot_valid[2];
  uint32_t slot_seq[2];
  char card_id[LS_INV_ID_CHARS + 1u];
  uint32_t card_count_hint;
  uint8_t has_inventory;
  uint8_t foreign_journal;  // journal holds entries of another inventory (LS-08)
  uint8_t load_fail[2];     // stand A/B failed CRC or reading during load
  uint8_t card_failed;      // LS-04 after repeated verify/write failures
  LsStatus boot_status;

  // Flash journal.
  LsJournal j;

  // State writer.
  uint8_t wr_phase;
  uint8_t wr_slot;
  uint8_t wr_import;
  uint8_t wr_failures;
  uint32_t wr_retry_ms;
  uint32_t wr_piece;
  uint32_t wr_vpiece;
  uint32_t wr_seq;
  uint32_t wr_base;
  uint32_t wr_complete;
  uint32_t wr_spool_max;
  uint16_t wr_marks_head;
  uint16_t wr_marks_count;
  uint32_t wr_crc_acc;
  uint32_t wr_vcrc_acc;
  LsStore* import_store;
  LsStore* abandoned_import;  // failed import store, freed by the device glue
  uint8_t import_archive;     // W1: stage archive, cold and comment files as *.new until the stand is verified
  uint32_t last_stand_seq;
  uint32_t dirty_since_ms;
  uint8_t force_write;
  uint32_t now_ms;

  // History file in use.
  uint32_t hist_file;
  uint32_t hist_used;
  // Archive record scratch (PSRAM): hot + cold + comments, 4 KB.
  uint8_t arch_buf[LS_ARCHIVE_RECORD_BYTES];
};

void lsPathState(uint8_t slot, char* out, size_t n);
void lsPathExportSlot(uint32_t slot, char* out, size_t n);
void lsPathHistoryFile(uint32_t file, char* out, size_t n);

// Whether the card already carries an inventory under /spoolmanscale.
bool lsStorageCardHasInventory(const LsIo* io);

// Pure card probe for setup/boot decisions (K1): tells apart an empty card,
// our own inventory, another inventory, a newer/older format, unreadable heads
// and marker files without a valid stand. Never writes to the card.
enum LsCardProbeState : uint8_t {
  LS_CARD_NONE = 0,
  LS_CARD_OWN = 1,
  LS_CARD_FOREIGN = 2,
  LS_CARD_NEWER = 3,
  LS_CARD_OLDER = 4,
  LS_CARD_UNREADABLE = 5,
  LS_CARD_BROKEN = 6,
};
struct LsCardProbeInfo {
  uint8_t state;
  char inventory_id[LS_INV_ID_CHARS + 1u];
  uint32_t seq;
};
LsCardProbeInfo lsStorageProbeCard(const LsIo* io, const char* expected_id);
// Wipes the flash journal only (explicit user reset/wipe).
bool lsStorageJournalWipe(const LsIo* io);

// Creates /spoolmanscale/ with all files in fixed size, a random inventory
// id from random_bits and the first empty stand. Files that exist are never
// truncated; a wrong size answers LS_ERR_CARD_BAD. The first stand is
// written through the normal writer (step it with lsStorageStep).
LsStatus lsStorageSetup(const LsIo* io, LsStore* store, LsArchiveIndex* archive,
                        uint64_t random_bits, LsStorage* dev);

// Boot: scans the journal, checks the card and starts the background load.
// Returns LS_OK when loading started (lsStorageLoading() is true until the
// step finished it), LS_ERR_NO_CARD (LS-02), LS_ERR_CARD_BAD (LS-03),
// LS_ERR_NO_STAND (LS-06), LS_ERR_FORMAT_NEWER (LS-12), LS_ERR_FOREIGN
// (LS-07/08, card untouched).
LsStatus lsStorageBoot(const LsIo* io, LsStore* store, LsArchiveIndex* archive,
                       const LsBootCfg& cfg, LsStorage* dev);

bool lsStorageLoading(const LsStorage* dev);
bool lsStorageJournalPrepare(LsStorage* dev);  // calm moment: one erase at most
bool lsStorageJournalHasRoom(const LsStorage* dev, size_t len);
LsStatus lsStorageJournalAppend(LsStorage* dev, const uint8_t* entry, size_t len);
void lsStorageJournalRelease(LsStorage* dev, uint32_t upto_seq);

// One loop pass: advances the background load, at most one 4 KB state piece
// (paused while busy: tag on the reader or load on the scale) and, when calm,
// prepares the next journal sector. dirty/5 minute logic is inside.
void lsStorageStep(LsStorage* dev, bool calm, uint32_t now_ms, bool busy = false);

// Import: write new_store as a new stand (head last), verify, then switch.
// During parsing cold/comment/archive files are staged in *.new files; they
// replace the active files only when the new stand verified successfully.
LsStatus lsStorageImportStagePrepare(LsStorage* dev);
void lsStorageImportStageAbort(LsStorage* dev);
bool lsStorageImportBegin(LsStorage* dev, LsStore* new_store);
bool lsStorageImportPending(const LsStorage* dev);

// Further fixed-size files on the card.
LsStatus lsStorageCommentWrite(LsStorage* dev, uint32_t slot, const char* text);
LsStatus lsStorageCommentRead(LsStorage* dev, uint32_t slot, char* out, size_t out_size);
// Entity kind: LS_TYPE_SPOOL, LS_TYPE_FILAMENT or LS_TYPE_VENDOR.
LsStatus lsStorageCommentWriteFor(LsStorage* dev, uint8_t type, uint32_t slot, const char* text);
LsStatus lsStorageCommentReadFor(LsStorage* dev, uint8_t type, uint32_t slot, char* out, size_t out_size);
// Cold field files (long fields, extras).
LsStatus lsStorageColdWrite(LsStorage* dev, uint8_t type, uint32_t slot, const void* rec);
LsStatus lsStorageColdRead(LsStorage* dev, uint8_t type, uint32_t slot, void* rec);
LsStatus lsStorageArchiveAdd(LsStorage* dev, const LsSpoolRec& spool,
                             const LsFilamentRec& fil, const LsVendorRec& ven);
LsStatus lsStorageArchiveAddEx(LsStorage* dev, const LsSpoolRec& spool,
                               const LsFilamentRec& fil, const LsVendorRec& ven,
                               const char* const comments[3]);
LsStatus lsStorageArchiveBatchAddEx(LsStorage* dev, const LsSpoolRec& spool,
                                    const LsFilamentRec& fil, const LsVendorRec& ven,
                                    const char* const comments[3]);
LsStatus lsStorageArchiveCommentRead(LsStorage* dev, uint32_t slot, uint8_t which,
                                     char* out, size_t out_size);
// Batch archive write (import): add a record to the archive file and the
// in-memory index without touching the index file, then commit the index file
// once. The record and index files are each opened once per batch instead of
// once per entry. Commit writes the entries first and the header (count) last,
// so a power cut before the header leaves the previous index intact.
LsStatus lsStorageArchiveBatchAdd(LsStorage* dev, const LsSpoolRec& spool,
                                  const LsFilamentRec& fil, const LsVendorRec& ven);
LsStatus lsStorageArchiveBatchCommit(LsStorage* dev);
LsStatus lsStorageArchiveRead(LsStorage* dev, uint32_t slot, LsSpoolRec& spool,
                              LsFilamentRec& fil, LsVendorRec& ven);
// Re-reads the active archive index into PSRAM (abort of a staged import).
LsStatus lsStorageArchiveReload(LsStorage* dev);
// Removes the archive entry at slot, moving the last record into the gap.
LsStatus lsStorageArchiveRemove(LsStorage* dev, uint32_t slot);
// Empties the archive index (new header with count 0; import).
LsStatus lsStorageArchiveReset(LsStorage* dev);
bool lsStorageHistoryAppend(LsStorage* dev, const LsHistoryEvent& e);
bool lsStorageHistoryRollover(LsStorage* dev);
uint32_t lsStorageHistoryUsed(const LsStorage* dev);
LsStatus lsStorageWriteInfo(LsStorage* dev);
