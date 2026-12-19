#include "services/local_storage.h"

#include <string.h>

#include "services/local_store_internal.h"

static const char* archivePath(const LsStorage* dev, bool index) {
  const bool temp = dev && dev->import_archive;
  if (index) return temp ? LS_PATH_ARCHIVE_INDEX_NEW : LS_PATH_ARCHIVE_INDEX;
  return temp ? LS_PATH_ARCHIVE_NEW : LS_PATH_ARCHIVE;
}

static void archiveIndexHeader(uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES], uint32_t count) {
  memset(hdr, 0, LS_ARCHIVE_INDEX_HEADER_BYTES);
  for (int off = 0; off < 32; off += 16) {
    uint8_t* h = hdr + off;
    lsPutU32(h, LS_ARCHIVE_INDEX_MAGIC);
    h[4] = LS_FORMAT_VERSION;
    lsPutU32(h + 8, count);
    lsPutU32(h + 12, lsCrc32(h, 12));
  }
}

static LsStatus archiveAddRecord(LsStorage* dev, const LsSpoolRec& spool,
                                 const LsFilamentRec& fil, const LsVendorRec& ven,
                                 const char* const comments[3]) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  if (a->count >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_ARCHIVE_FULL;  // LS-18
  if (lsArchiveFindByNumber(a, spool.id) >= 0 || lsArchiveKeyTaken(a, spool.ss_key))
    return LS_ERR_DUPLICATE;
  LsArchiveInput in = { &spool, &fil, &ven, { nullptr, nullptr, nullptr } };
  if (comments) {
    in.comments[0] = comments[0];
    in.comments[1] = comments[1];
    in.comments[2] = comments[2];
  }
  if (lsArchiveRecordEncodeFull(in, dev->arch_buf, sizeof(dev->arch_buf)) != LS_ARCHIVE_RECORD_BYTES)
    return LS_ERR_COMMENT;
  const uint32_t slot = a->count;
  if (!dev->io->file_write(dev->io->ctx, archivePath(dev, false), slot * LS_ARCHIVE_RECORD_BYTES,
                           dev->arch_buf, LS_ARCHIVE_RECORD_BYTES))
    return LS_ERR_IO;
  const LsStatus st = lsArchiveIndexAdd(a, spool);
  if (st == LS_OK && dev->store) lsStoreTagSeedLegacy(dev->store, LS_TYPE_SPOOL, spool.id, spool);
  return st;
}

LsStatus lsStorageArchiveAdd(LsStorage* dev, const LsSpoolRec& spool,
                             const LsFilamentRec& fil, const LsVendorRec& ven) {
  return lsStorageArchiveAddEx(dev, spool, fil, ven, nullptr);
}

LsStatus lsStorageArchiveAddEx(LsStorage* dev, const LsSpoolRec& spool,
                               const LsFilamentRec& fil, const LsVendorRec& ven,
                               const char* const comments[3]) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  if (a->count >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_ARCHIVE_FULL;  // LS-18
  if (lsArchiveFindByNumber(a, spool.id) >= 0 || lsArchiveKeyTaken(a, spool.ss_key))
    return LS_ERR_DUPLICATE;
  const uint32_t slot = a->count;
  const LsStatus ast = archiveAddRecord(dev, spool, fil, ven, comments);
  if (ast != LS_OK) return ast;
  if (!dev->io->file_write(dev->io->ctx, archivePath(dev, true),
                           LS_ARCHIVE_INDEX_HEADER_BYTES + slot * LS_ARCHIVE_INDEX_BYTES,
                           (const uint8_t*)&a->entries[slot], LS_ARCHIVE_INDEX_BYTES)) {
    a->count = slot;
    return LS_ERR_IO;
  }
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, a->count);
  if (!dev->io->file_write(dev->io->ctx, archivePath(dev, true), 0, hdr, sizeof(hdr))) {
    a->count = slot;
    memset(&a->entries[slot], 0, sizeof(a->entries[slot]));
    return LS_ERR_IO;
  }
  return LS_OK;
}

LsStatus lsStorageArchiveBatchAdd(LsStorage* dev, const LsSpoolRec& spool,
                                  const LsFilamentRec& fil, const LsVendorRec& ven) {
  return archiveAddRecord(dev, spool, fil, ven, nullptr);
}

LsStatus lsStorageArchiveBatchAddEx(LsStorage* dev, const LsSpoolRec& spool,
                                    const LsFilamentRec& fil, const LsVendorRec& ven,
                                    const char* const comments[3]) {
  return archiveAddRecord(dev, spool, fil, ven, comments);
}

LsStatus lsStorageArchiveBatchCommit(LsStorage* dev) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  if (a->count > 0 &&
      !dev->io->file_write(dev->io->ctx, archivePath(dev, true),
                           LS_ARCHIVE_INDEX_HEADER_BYTES,
                           (const uint8_t*)a->entries,
                           a->count * LS_ARCHIVE_INDEX_BYTES))
    return LS_ERR_IO;
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, a->count);
  if (!dev->io->file_write(dev->io->ctx, archivePath(dev, true), 0, hdr, sizeof(hdr)))
    return LS_ERR_IO;
  return LS_OK;
}

LsStatus lsStorageArchiveRead(LsStorage* dev, uint32_t slot, LsSpoolRec& spool,
                              LsFilamentRec& fil, LsVendorRec& ven) {
  if (!dev || !dev->io || slot >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_BAD_ARG;
  if (!dev->io->file_read(dev->io->ctx, archivePath(dev, false), slot * LS_ARCHIVE_RECORD_BYTES,
                          dev->arch_buf, LS_ARCHIVE_RECORD_BYTES))
    return LS_ERR_IO;
  return lsArchiveRecordDecode(dev->arch_buf, LS_ARCHIVE_RECORD_BYTES, spool, fil, ven);
}

static bool archiveHeaderValid(const uint8_t* h, uint32_t* count) {
  if (lsGetU32(h) != LS_ARCHIVE_INDEX_MAGIC || h[4] != LS_FORMAT_VERSION ||
      lsGetU32(h + 12) != lsCrc32(h, 12)) return false;
  const uint32_t n = lsGetU32(h + 8);
  if (n > LS_MAX_ARCHIVE_SPOOLS) return false;
  *count = n;
  return true;
}

LsStatus lsStorageArchiveReload(LsStorage* dev) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  LsArchiveIndex* a = dev->archive;
  lsArchiveInit(a);
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  if (!dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE_INDEX, 0, hdr, sizeof(hdr)))
    return LS_OK;
  uint32_t count = 0;
  bool recover = false;
  if (!archiveHeaderValid(hdr, &count) && !archiveHeaderValid(hdr + 16, &count)) {
    recover = true;
    count = LS_MAX_ARCHIVE_SPOOLS;
  }
  const uint32_t payload = LS_MAX_ARCHIVE_SPOOLS * LS_ARCHIVE_INDEX_BYTES;
  for (uint32_t off = 0; off < payload; off += LS_STATE_PIECE_BYTES) {
    uint32_t len = payload - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    if (!dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE_INDEX,
                            LS_ARCHIVE_INDEX_HEADER_BYTES + off, dev->load_buf, len)) {
      lsArchiveInit(a);
      return LS_ERR_IO;
    }
    memcpy((uint8_t*)&a->entries[0] + off, dev->load_buf, len);
  }
  if (recover) {
    uint32_t n = 0;
    for (; n < LS_MAX_ARCHIVE_SPOOLS; n++) {
      const LsArchiveIndexEntry& e = a->entries[n];
      if (e.spool_id == 0 || !lsArchiveIndexEntryValid(&e)) break;
    }
    count = n;
  }
  a->count = count;
  return LS_OK;
}

LsStatus lsStorageArchiveCommentRead(LsStorage* dev, uint32_t slot, uint8_t which,
                                     char* out, size_t out_size) {
  if (!dev || !dev->io || slot >= LS_MAX_ARCHIVE_SPOOLS || which > 2) return LS_ERR_BAD_ARG;
  if (out && out_size) out[0] = '\0';
  if (!dev->io->file_read(dev->io->ctx, archivePath(dev, false), slot * LS_ARCHIVE_RECORD_BYTES,
                          dev->arch_buf, LS_ARCHIVE_RECORD_BYTES))
    return LS_ERR_IO;
  size_t pos = LS_AR_OFF_COMMENTS;
  for (uint8_t i = 0; i < 3; i++) {
    if (pos + 2 > LS_AR_OFF_CRC) return LS_ERR_CORRUPT;
    const size_t n = (size_t)dev->arch_buf[pos] | ((size_t)dev->arch_buf[pos + 1] << 8);
    pos += 2;
    if (pos + n > LS_AR_OFF_CRC) return LS_ERR_CORRUPT;
    if (i == which) {
      if (out && out_size) {
        const size_t copy = n < out_size - 1 ? n : out_size - 1;
        if (copy) memcpy(out, dev->arch_buf + pos, copy);
        out[copy] = '\0';
      }
      return LS_OK;
    }
    pos += n;
  }
  return LS_ERR_CORRUPT;
}

LsStatus lsStorageArchiveReset(LsStorage* dev) {
  if (!dev || !dev->io || !dev->archive) return LS_ERR_BAD_ARG;
  lsArchiveInit(dev->archive);
  uint8_t hdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  archiveIndexHeader(hdr, 0);
  if (!dev->io->file_write(dev->io->ctx, archivePath(dev, true), 0, hdr, sizeof(hdr)))
    return LS_ERR_IO;
  memset(dev->load_buf, 0, LS_STATE_PIECE_BYTES);
  const uint32_t payload = LS_MAX_ARCHIVE_SPOOLS * LS_ARCHIVE_INDEX_BYTES;
  for (uint32_t off = 0; off < payload; off += LS_STATE_PIECE_BYTES) {
    uint32_t len = payload - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    if (!dev->io->file_write(dev->io->ctx, archivePath(dev, true), LS_ARCHIVE_INDEX_HEADER_BYTES + off,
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
    if (!dev->io->file_read(dev->io->ctx, LS_PATH_ARCHIVE, last * LS_ARCHIVE_RECORD_BYTES,
                            dev->arch_buf, LS_ARCHIVE_RECORD_BYTES))
      return LS_ERR_IO;
    if (!dev->io->file_write(dev->io->ctx, LS_PATH_ARCHIVE, slot * LS_ARCHIVE_RECORD_BYTES,
                             dev->arch_buf, LS_ARCHIVE_RECORD_BYTES))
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

// ------------------------------------------------------------
//  Cold files and comments per entity kind
// ------------------------------------------------------------

static const char* coldPath(const LsStorage* dev, uint8_t type, uint32_t* slots) {
  const bool temp = dev && dev->import_archive;
  if (type == LS_TYPE_VENDOR) { *slots = LS_MAX_VENDORS; return temp ? LS_PATH_VENDOR_COLD_NEW : LS_PATH_VENDOR_COLD; }
  if (type == LS_TYPE_FILAMENT) { *slots = LS_MAX_FILAMENTS; return temp ? LS_PATH_FILAMENT_COLD_NEW : LS_PATH_FILAMENT_COLD; }
  if (type == LS_TYPE_SPOOL) { *slots = LS_MAX_ACTIVE_SPOOLS; return temp ? LS_PATH_SPOOL_COLD_NEW : LS_PATH_SPOOL_COLD; }
  *slots = 0;
  return nullptr;
}

static uint32_t coldSlotBytes(uint8_t type) {
  if (type == LS_TYPE_VENDOR) return LS_VENDOR_COLD_SLOT;
  if (type == LS_TYPE_FILAMENT) return LS_FILAMENT_COLD_SLOT;
  return LS_SPOOL_COLD_SLOT;
}

LsStatus lsStorageColdWrite(LsStorage* dev, uint8_t type, uint32_t slot, const void* rec) {
  if (!dev || !dev->io || !rec) return LS_ERR_BAD_ARG;
  uint32_t max_slots = 0;
  const char* path = coldPath(dev, type, &max_slots);
  if (!path || slot >= max_slots) return LS_ERR_BAD_ARG;
  memset(dev->load_buf, 0, LS_STATE_PIECE_BYTES);
  LsStatus st;
  if (type == LS_TYPE_VENDOR) st = lsVendorColdEncode(*(const LsVendorRec*)rec, dev->load_buf, LS_VENDOR_COLD_BYTES);
  else if (type == LS_TYPE_FILAMENT) st = lsFilamentColdEncode(*(const LsFilamentRec*)rec, dev->load_buf, LS_FILAMENT_COLD_BYTES);
  else st = lsSpoolColdEncode(*(const LsSpoolRec*)rec, dev->load_buf, LS_SPOOL_COLD_BYTES);
  if (st != LS_OK) return st;
  const uint32_t stride = coldSlotBytes(type);
  if (!dev->io->file_write(dev->io->ctx, path, slot * stride, dev->load_buf, stride))
    return LS_ERR_IO;
  return LS_OK;
}

LsStatus lsStorageColdRead(LsStorage* dev, uint8_t type, uint32_t slot, void* rec) {
  if (!dev || !dev->io || !rec) return LS_ERR_BAD_ARG;
  uint32_t max_slots = 0;
  const char* path = coldPath(dev, type, &max_slots);
  if (!path || slot >= max_slots) return LS_ERR_BAD_ARG;
  const uint32_t stride = coldSlotBytes(type);
  if (!dev->io->file_read(dev->io->ctx, path, slot * stride, dev->load_buf, stride))
    return LS_ERR_IO;
  if (type == LS_TYPE_VENDOR) return lsVendorColdDecode(dev->load_buf, stride, *(LsVendorRec*)rec);
  if (type == LS_TYPE_FILAMENT) return lsFilamentColdDecode(dev->load_buf, stride, *(LsFilamentRec*)rec);
  return lsSpoolColdDecode(dev->load_buf, stride, *(LsSpoolRec*)rec);
}

static const char* commentPath(const LsStorage* dev, uint8_t type, uint32_t* slots) {
  const bool temp = dev && dev->import_archive;
  if (type == LS_TYPE_SPOOL) { *slots = LS_MAX_ACTIVE_SPOOLS; return temp ? LS_PATH_COMMENTS_NEW : LS_PATH_COMMENTS; }
  if (type == LS_TYPE_FILAMENT) { *slots = LS_MAX_FILAMENTS; return temp ? LS_PATH_FILAMENT_COMMENTS_NEW : LS_PATH_FILAMENT_COMMENTS; }
  if (type == LS_TYPE_VENDOR) { *slots = LS_MAX_VENDORS; return temp ? LS_PATH_VENDOR_COMMENTS_NEW : LS_PATH_VENDOR_COMMENTS; }
  *slots = 0;
  return nullptr;
}

LsStatus lsStorageCommentWriteFor(LsStorage* dev, uint8_t type, uint32_t slot, const char* text) {
  if (!dev || !dev->io || !text) return LS_ERR_BAD_ARG;
  uint32_t max_slots = 0;
  const char* path = commentPath(dev, type, &max_slots);
  if (!path || slot >= max_slots) return LS_ERR_BAD_ARG;
  if (!lsCommentValid(text)) return LS_ERR_COMMENT;
  memset(dev->load_buf, 0, LS_MAX_COMMENT_BYTES);
  const size_t n = strlen(text);
  if (n > LS_MAX_COMMENT_BYTES) return LS_ERR_COMMENT;
  memcpy(dev->load_buf, text, n);
  if (!dev->io->file_write(dev->io->ctx, path, slot * LS_MAX_COMMENT_BYTES,
                           dev->load_buf, LS_MAX_COMMENT_BYTES))
    return LS_ERR_IO;
  return LS_OK;
}

LsStatus lsStorageCommentReadFor(LsStorage* dev, uint8_t type, uint32_t slot, char* out, size_t out_size) {
  if (!dev || !dev->io || !out || out_size == 0) return LS_ERR_BAD_ARG;
  out[0] = '\0';
  uint32_t max_slots = 0;
  const char* path = commentPath(dev, type, &max_slots);
  if (!path || slot >= max_slots) return LS_ERR_BAD_ARG;
  if (!dev->io->file_read(dev->io->ctx, path, slot * LS_MAX_COMMENT_BYTES,
                          dev->load_buf, LS_MAX_COMMENT_BYTES))
    return LS_ERR_IO;
  const size_t n = (out_size - 1) < LS_MAX_COMMENT_BYTES ? (out_size - 1) : LS_MAX_COMMENT_BYTES;
  memcpy(out, dev->load_buf, n);
  out[n] = '\0';
  return LS_OK;
}

LsStatus lsStorageCommentWrite(LsStorage* dev, uint32_t slot, const char* text) {
  return lsStorageCommentWriteFor(dev, LS_TYPE_SPOOL, slot, text);
}

LsStatus lsStorageCommentRead(LsStorage* dev, uint32_t slot, char* out, size_t out_size) {
  return lsStorageCommentReadFor(dev, LS_TYPE_SPOOL, slot, out, out_size);
}
