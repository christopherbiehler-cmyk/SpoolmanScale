#include "services/local_archive.h"

#include <stdio.h>
#include <stdlib.h>
#include <initializer_list>
#include <string.h>

#include "services/local_spoolman_json.h"

bool lsBodyArchived(const uint8_t* body, size_t len, bool* want) {
  if (!body || len < 10) return false;
  const char* p = strstr((const char*)body, "\"archived\"");
  if (!p) return false;
  p += 10;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != ':') return false;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  if (strncmp(p, "true", 4) == 0) { *want = true; return true; }
  if (strncmp(p, "false", 5) == 0) { *want = false; return true; }
  return false;
}

bool lsBodyHasOtherFields(const uint8_t* body, size_t len) {
  if (!body || len < 10) return false;
  const char* b = (const char*)body;
  for (const char* k : { "remaining_weight", "initial_weight", "spool_weight",
                         "location", "lot_nr", "filament_id" }) {
    if (strstr(b, k)) return true;
  }
  return false;
}

size_t lsStripArchived(const uint8_t* body, size_t len, char* out, size_t n) {
  if (!body || !out || n < 2) return 0;
  const char* b = (const char*)body;
  const char* p = strstr(b, "\"archived\"");
  if (!p) return 0;
  const char* colon = strchr(p + 10, ':');
  if (!colon) return 0;
  const char* start = p;
  const char* end = colon + 1;
  while (end < b + len && (*end == ' ' || *end == '\t')) end++;
  while (end < b + len && strchr("truefals", *end)) end++;
  const char* copy_end = end;
  if (copy_end < b + len && *copy_end == ',') copy_end++;
  else if (start > b && *(start - 1) == ',') start--;
  size_t head = (size_t)(start - b);
  if (head >= n) head = n - 1;
  memcpy(out, b, head);
  size_t tail = (size_t)((b + len) - copy_end);
  if (head + tail >= n) tail = n - head - 1;
  memcpy(out + head, copy_end, tail);
  out[head + tail] = '\0';
  return head + tail;
}

bool lsArchiveSetAck(LsStorage* dev, uint32_t seq, const char* name) {
  if (!dev || !dev->store) return false;
  LsStore* store = dev->store;
  uint8_t slot = LS_CONSUMER_SLOTS - 1;
  for (uint8_t i = 0; i < LS_CONSUMER_SLOTS; i++) {
    if (store->consumers[i].name[0] && name &&
        strncmp(store->consumers[i].name, name, LS_CONSUMER_NAME_MAX) == 0) { slot = i; break; }
    if (!store->consumers[i].name[0]) slot = i;
  }
  uint8_t pay[5];
  lsPayloadAck(slot, seq, pay);
  const uint32_t eseq = lsStoreNextSeq(store);
  LsEntryView ev = {};
  ev.type = LS_ENTRY_ACK;
  ev.seq = eseq;
  snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", store->inventory_id);
  ev.payload = pay;
  ev.payload_len = 5;
  uint8_t ent[LS_ENTRY_OVERHEAD + 8];
  const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
  if (!elen || lsStorageJournalAppend(dev, ent, elen) != LS_OK ||
      lsStoreApplyEntry(store, ent, elen) != LS_OK) return false;
  return true;
}

static int archErr(char* out, size_t n, int http, const char* code, const char* msg) {
  snprintf(out, n, "{\"message\":\"%s\",\"code\":\"%s\"}", msg, code);
  return http;
}

static bool appendEntry(LsStorage* dev, uint8_t type, const uint8_t* rec, size_t rec_len) {
  LsStore* st = dev->store;
  const uint32_t seq = lsStoreNextSeq(st);
  LsEntryView ev = {};
  ev.type = type;
  ev.seq = seq;
  snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", st->inventory_id);
  ev.payload = rec;
  ev.payload_len = (uint16_t)rec_len;
  uint8_t ent[LS_ENTRY_OVERHEAD + LS_SPOOL_RECORD_BYTES];
  const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
  if (!elen) return false;
  if (lsStorageJournalAppend(dev, ent, elen) != LS_OK) return false;
  return lsStoreApplyEntry(dev->store, ent, elen) == LS_OK;
}

static int archiveOne(LsStorage* dev, uint32_t id, char* out, size_t n) {
  LsStore* store = dev->store;
  const int slot = lsStoreFindSpoolById(store, id);
  if (slot < 0) return archErr(out, n, 404, "", "not found");
  LsSpoolRec sp; LsFilamentRec fil = {}; LsVendorRec ven = {};
  (void)lsStoreGetSpool(store, slot, sp);
  const int fs = lsStoreFindFilamentById(store, sp.filament_id);
  if (fs >= 0) (void)lsStoreGetFilament(store, fs, fil);
  if (fil.id) {
    const int vs = lsStoreFindVendorById(store, fil.vendor_id);
    if (vs >= 0) (void)lsStoreGetVendor(store, vs, ven);
  }
  sp.archived = 1;
  const LsStatus ast = lsStorageArchiveAdd(dev, sp, fil, ven);
  if (ast == LS_ERR_ARCHIVE_FULL) return archErr(out, n, 422, "LS-18", "archive full");
  if (ast == LS_ERR_DUPLICATE) return archErr(out, n, 409, "", "already archived");
  if (ast != LS_OK) return archErr(out, n, 500, "LS-14", "archive write");
  uint8_t pay[8];
  lsPayloadDelete(LS_TYPE_SPOOL, id, pay);
  if (!appendEntry(dev, LS_ENTRY_DELETE, pay, 5)) return archErr(out, n, 500, "LS-14", "commit failed");
  snprintf(out, n, "{\"id\":%u,\"archived\":true}", (unsigned)id);
  return 200;
}

static int restoreOne(LsStorage* dev, uint32_t id, char* out, size_t n) {
  LsStore* store = dev->store;
  LsArchiveIndex* arch = dev->archive;
  if (lsStoreFindSpoolById(store, id) >= 0) {
    snprintf(out, n, "{\"id\":%u,\"archived\":false}", (unsigned)id);
    return 200;
  }
  const int idx = lsArchiveFindByNumber(arch, id);
  if (idx < 0) return archErr(out, n, 404, "", "not archived");
  LsSpoolRec sp; LsFilamentRec fil; LsVendorRec ven;
  if (lsStorageArchiveRead(dev, (uint32_t)idx, sp, fil, ven) != LS_OK)
    return archErr(out, n, 500, "LS-14", "archive read");
  if (fil.id && lsStoreFindVendorById(store, fil.vendor_id) < 0 && ven.id) {
    uint8_t vrec[LS_VENDOR_RECORD_BYTES];
    if (lsVendorEncode(ven, vrec, sizeof(vrec)) != LS_OK ||
        !appendEntry(dev, LS_ENTRY_NEW_VENDOR, vrec, sizeof(vrec)))
      return archErr(out, n, 500, "LS-14", "restore vendor");
  }
  if (fil.id && lsStoreFindFilamentById(store, fil.id) < 0) {
    uint8_t frec[LS_FILAMENT_RECORD_BYTES];
    if (lsFilamentEncode(fil, frec, sizeof(frec)) != LS_OK ||
        !appendEntry(dev, LS_ENTRY_NEW_FILAMENT, frec, sizeof(frec)))
      return archErr(out, n, 500, "LS-14", "restore filament");
  }
  uint8_t srec[LS_SPOOL_RECORD_BYTES];
  sp.archived = 0;
  sp.rev_seq = dev->store->seq + 1u;
  if (lsSpoolEncode(sp, srec, sizeof(srec)) != LS_OK)
    return archErr(out, n, 500, "LS-14", "restore encode");
  if (!appendEntry(dev, LS_ENTRY_NEW_SPOOL, srec, sizeof(srec)))
    return archErr(out, n, 500, "LS-14", "restore spool");
  (void)lsStorageArchiveRemove(dev, (uint32_t)idx);
  snprintf(out, n, "{\"id\":%u,\"archived\":false}", (unsigned)id);
  return 200;
}

int lsArchiveOp(LsStorage* dev, uint32_t id, uint8_t op, char* out, size_t n) {
  if (!dev || !dev->store || !dev->archive || !out || n < 16) return 503;
  if (op == 1) return archiveOne(dev, id, out, n);
  if (op == 2) return restoreOne(dev, id, out, n);
  if (op == 3) {
    const int idx = lsArchiveFindByNumber(dev->archive, id);
    if (idx < 0) return archErr(out, n, 404, "", "not found");
    if (lsStorageArchiveRemove(dev, (uint32_t)idx) != LS_OK)
      return archErr(out, n, 500, "LS-14", "archive remove");
    snprintf(out, n, "{}");
    return 200;
  }
  return archErr(out, n, 400, "", "op");
}

bool lsArchiveExportJson(void* devp, LsExportSink sink, void* sink_ctx) {
  LsStorage* dev = (LsStorage*)devp;
  if (!dev || !dev->archive || !dev->store) return true;
  char* buf = (char*)malloc(4096);
  if (!buf) return false;
  const LsArchiveIndex* arch = dev->archive;
  bool first = true;
  bool ok = true;
  for (uint32_t i = 0; i < arch->count && ok; i++) {
    LsSpoolRec sp; LsFilamentRec fil; LsVendorRec ven;
    if (lsStorageArchiveRead(dev, i, sp, fil, ven) != LS_OK) continue;
    Jw w;
    jwInit(&w, buf, 4096);
    sp.archived = 1;
    jwSpool(&w, sp, fil.id ? &fil : nullptr, ven.id ? &ven : nullptr, nullptr);
    if (!w.ok) { ok = false; break; }
    if (!first && !sink(sink_ctx, ",", 1)) { ok = false; break; }
    first = false;
    if (!sink(sink_ctx, buf, w.pos)) { ok = false; break; }
  }
  free(buf);
  return ok;
}

bool lsArchiveReconcile(LsStorage* dev) {
  if (!dev || !dev->store || !dev->archive) return false;
  LsArchiveIndex* arch = dev->archive;
  LsStore* store = dev->store;
  bool changed = false;
  for (uint32_t i = 0; i < arch->count; ) {
    const LsArchiveIndexEntry& ae = arch->entries[i];
    const int slot = lsStoreFindSpoolById(store, ae.spool_id);
    if (slot < 0) { i++; continue; }
    LsSpoolRec sp;
    if (lsStoreGetSpool(store, slot, sp) != LS_OK) { i++; continue; }
    if (sp.rev_seq > ae.rev_seq) {
      if (lsStorageArchiveRemove(dev, i) == LS_OK) { changed = true; continue; }
      i++;
    } else {
      (void)lsStoreUnslotSpool(store, ae.spool_id);
      changed = true;
      i++;
    }
  }
  return changed;
}

bool lsArchiveTestCorruptStands(LsStorage* dev) {
  if (!dev || !dev->io || !dev->io->file_write) return false;
  uint8_t bad[8] = { 0 };
  const bool a = dev->io->file_write(dev->io->ctx, LS_PATH_STATE_A, 0, bad, sizeof(bad));
  const bool b = dev->io->file_write(dev->io->ctx, LS_PATH_STATE_B, 0, bad, sizeof(bad));
  return a && b;
}
