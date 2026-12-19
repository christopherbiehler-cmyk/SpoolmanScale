#include "services/local_archive.h"

#include <stdio.h>
#include <stdlib.h>
#include <initializer_list>
#include <string.h>
#include <time.h>

#include "services/local_spoolman_json.h"
#include "services/local_store_internal.h"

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
  for (const char* k : { "remaining_weight", "used_weight", "initial_weight", "spool_weight",
                         "price", "location", "lot_nr", "filament_id", "comment", "extra" }) {
    if (strstr(b, k)) return true;
  }
  return false;
}

static bool alphaKey(const char* k, size_t n, const char* const* allowed, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (strlen(allowed[i]) == n && strncmp(k, allowed[i], n) == 0) return true;
  }
  return false;
}

static bool skipJsonValue(const char** pp, const char* end) {
  const char* p = *pp;
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  if (p >= end) { *pp = p; return false; }
  if (*p == '"') {
    p++;
    while (p < end) {
      if (*p == '\\') { p += 2; continue; }
      if (*p == '"') { p++; *pp = p; return true; }
      p++;
    }
    *pp = p; return false;
  }
  if (*p == '{' || *p == '[') {
    int depth = 0; bool str = false;
    while (p < end) {
      if (str) {
        if (*p == '\\') { p += 2; continue; }
        if (*p == '"') str = false;
      } else if (*p == '"') str = true;
      else if (*p == '{' || *p == '[') depth++;
      else if (*p == '}' || *p == ']') { depth--; if (depth == 0) { p++; break; } }
      p++;
    }
    *pp = p; return depth == 0;
  }
  while (p < end && *p != ',' && *p != '}' && *p != ']') p++;
  *pp = p; return true;
}

bool lsBodyUnknownField(const uint8_t* body, size_t len, const char* const* allowed,
                        size_t count, char* out) {
  const char* p = (const char*)body;
  const char* end = p + len;
  if (out) out[0] = '\0';
  if (!body || len == 0) return false;
  while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
  if (p >= end || *p != '{') return false;
  p++;
  for (;;) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',')) p++;
    if (p >= end || *p == '}') return false;
    if (*p != '"') return false;
    p++;
    char key[40];
    size_t kn = 0;
    while (p < end && *p != '"') {
      if (*p == '\\' && p + 1 < end) p++;
      if (kn + 1 < sizeof(key)) key[kn++] = *p;
      p++;
    }
    if (p >= end) return false;
    p++;
    key[kn] = '\0';
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    if (p >= end || *p != ':') return false;
    p++;
    if (!skipJsonValue(&p, end)) return false;
    if (!alphaKey(key, kn, allowed, count)) {
      if (out) snprintf(out, 32, "%s", key);
      return true;
    }
  }
}

bool lsBodyRevSeqValue(const uint8_t* body, size_t len, uint32_t* out) {
  if (!body || !out || len < 8) return false;
  const char* b = (const char*)body;
  const char* p = strstr(b, "\"rev_seq\"");
  if (!p) return false;
  p += 9;
  while (*p == ' ' || *p == '\t') p++;
  if (*p != ':') return false;
  p++;
  while (*p == ' ' || *p == '\t') p++;
  char* end = nullptr;
  const unsigned long v = strtoul(p, &end, 10);
  if (end == p) return false;
  *out = (uint32_t)v;
  return true;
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

size_t lsStripRevSeq(const uint8_t* body, size_t len, char* out, size_t n) {
  if (!body || !out || n < 2 || len < 8) return 0;
  const char* b = (const char*)body;
  const char* p = strstr(b, "\"rev_seq\"");
  if (!p) return 0;
  const char* colon = strchr(p + 9, ':');
  if (!colon) return 0;
  const char* start = p;
  const char* end = colon + 1;
  while (end < b + len && (*end == ' ' || *end == '\t')) end++;
  while (end < b + len && (strchr("-0123456789.eE+", *end) || *end == ' ')) end++;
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

static int archErrField(char* out, size_t n, const char* code,
                        const char* msg, const char* field) {
  snprintf(out, n, "{\"message\":\"%s\",\"code\":\"%s\",\"field\":\"%s\"}", msg, code, field);
  return 422;
}

struct ArchOut { char* out; size_t n; };
struct ArchSlice { const uint8_t* p; uint16_t len; };

// Appends one journal entry (and applies it to the store). Returns 0 or an
// HTTP status with the JSON error already in o.out.
static int journalCommit(LsStorage* dev, uint8_t type, uint32_t seq,
                         ArchSlice pay, ArchOut o) {
  if (!lsStorageJournalHasRoom(dev, LS_ENTRY_OVERHEAD + pay.len))
    return archErr(o.out, o.n, 503, "LS-05", "buffer full");
  uint8_t* ent = (uint8_t*)malloc(LS_ENTRY_OVERHEAD + pay.len);
  if (!ent) return archErr(o.out, o.n, 500, "LS-14", "no memory");
  LsEntryView ev = {};
  ev.type = type;
  ev.seq = seq;
  snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", dev->store->inventory_id);
  ev.payload = pay.p;
  ev.payload_len = pay.len;
  const size_t elen = lsEntryEncode(ev, ent, LS_ENTRY_OVERHEAD + pay.len);
  LsStatus jst = elen ? lsStorageJournalAppend(dev, ent, elen) : LS_ERR_BAD_ARG;
  if (jst == LS_OK) jst = lsStoreApplyEntry(dev->store, ent, elen);
  free(ent);
  if (jst == LS_OK) return 0;
  if (jst == LS_ERR_FULL) return archErr(o.out, o.n, 503, "LS-05", "buffer full");
  return archErr(o.out, o.n, 500, "LS-14", "commit failed");
}

static uint32_t wallSeconds() {
  const time_t t = time(nullptr);
  return t > 1000000000 ? (uint32_t)t : 0;
}

static void addHistory(LsStorage* dev, const char* key, uint32_t seq, uint8_t kind) {
  LsHistoryEvent e = {};
  e.seq = seq;
  e.time = wallSeconds();
  snprintf(e.ss_key, sizeof(e.ss_key), "%s", key ? key : "");
  e.source = LS_SOURCE_WEB;
  e.kind = kind;
  e.field_id = LS_FID_ARCHIVED;
  e.before = kind == LS_HIST_RESTORED ? 1.0f : 0.0f;
  e.after = kind == LS_HIST_RESTORED ? 0.0f : 1.0f;
  if (lsStorageHistoryAppend(dev, e)) return;
  if (lsStorageHistoryRollover(dev)) (void)lsStorageHistoryAppend(dev, e);
}

static bool freeVendorSlot(const LsStore* s) {
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++)
    if (lsRecordEmpty(&s->vendors[i][0])) return true;
  return false;
}
static bool freeFilamentSlot(const LsStore* s) {
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++)
    if (lsRecordEmpty(&s->filaments[i][0])) return true;
  return false;
}
static bool freeSpoolSlot(const LsStore* s) {
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++)
    if (lsRecordEmpty(&s->spools[i][0])) return true;
  return false;
}

static int archiveOne(LsStorage* dev, uint32_t id, char* out, size_t n) {
  LsStore* store = dev->store;
  const int slot = lsStoreFindSpoolById(store, id);
  if (slot < 0) return archErr(out, n, 404, "", "not found");
  if (dev->archive->count >= LS_MAX_ARCHIVE_SPOOLS)
    return archErr(out, n, 422, "LS-18", "archive full");
  LsSpoolRec sp = {}; LsFilamentRec fil = {}; LsVendorRec ven = {};
  (void)lsStoreGetSpool(store, slot, sp);
  (void)lsStorageColdRead(dev, LS_TYPE_SPOOL, (uint32_t)slot, &sp);
  const int fs = lsStoreFindFilamentById(store, sp.filament_id);
  int vs = -1;
  if (fs >= 0) {
    (void)lsStoreGetFilament(store, fs, fil);
    (void)lsStorageColdRead(dev, LS_TYPE_FILAMENT, (uint32_t)fs, &fil);
  }
  if (fil.id) {
    vs = lsStoreFindVendorById(store, fil.vendor_id);
    if (vs >= 0) {
      (void)lsStoreGetVendor(store, vs, ven);
      (void)lsStorageColdRead(dev, LS_TYPE_VENDOR, (uint32_t)vs, &ven);
    }
  }
  if (lsArchiveFindByNumber(dev->archive, id) >= 0 ||
      lsArchiveKeyTaken(dev->archive, sp.ss_key))
    return archErr(out, n, 409, "", "already archived");
  if (!lsStorageJournalHasRoom(dev, LS_ENTRY_OVERHEAD + 5))
    return archErr(out, n, 503, "LS-05", "buffer full");
  const uint32_t seq = lsStoreNextSeq(store);
  sp.rev_seq = seq;
  sp.archived = 1;
  char* cbuf = (char*)malloc(3u * LS_COMMENT_BUF_BYTES);
  if (!cbuf) return archErr(out, n, 500, "LS-14", "no memory");
  char* cptr[3] = { cbuf, cbuf + LS_COMMENT_BUF_BYTES, cbuf + 2u * LS_COMMENT_BUF_BYTES };
  (void)lsStorageCommentReadFor(dev, LS_TYPE_SPOOL, (uint32_t)slot, cptr[0], LS_COMMENT_BUF_BYTES);
  if (fs >= 0) (void)lsStorageCommentReadFor(dev, LS_TYPE_FILAMENT, (uint32_t)fs, cptr[1], LS_COMMENT_BUF_BYTES);
  if (vs >= 0) (void)lsStorageCommentReadFor(dev, LS_TYPE_VENDOR, (uint32_t)vs, cptr[2], LS_COMMENT_BUF_BYTES);
  const char* comments[3] = { cptr[0], cptr[1], cptr[2] };
  const LsStatus ast = lsStorageArchiveAddEx(dev, sp, fil, ven, comments);
  free(cbuf);
  if (ast == LS_ERR_ARCHIVE_FULL) return archErr(out, n, 422, "LS-18", "archive full");
  if (ast == LS_ERR_DUPLICATE) return archErr(out, n, 409, "", "already archived");
  if (ast == LS_ERR_COMMENT) return archErr(out, n, 422, "LS-23", "archive comments full");
  if (ast != LS_OK) return archErr(out, n, 500, "LS-14", "archive write");
  uint8_t pay[5];
  lsPayloadDelete(LS_TYPE_SPOOL, id, pay);
  const int cc = journalCommit(dev, LS_ENTRY_ARCHIVE, seq, { pay, 5 }, { out, n });
  if (cc) {
    // The archive index already holds the new record; roll it back so a
    // failed journal commit leaves the spool active as before.
    (void)lsStorageArchiveRemove(dev, dev->archive->count - 1);
    return cc;
  }
  addHistory(dev, sp.ss_key, seq, LS_HIST_ARCHIVED);
  snprintf(out, n, "{\"id\":%u,\"archived\":true}", (unsigned)id);
  return 200;
}

struct RestoreRecs {
  const LsSpoolRec* sp;
  const LsFilamentRec* fil;
  const LsVendorRec* ven;
  uint32_t vseq;
  uint32_t fseq;
  bool needVen;
  bool needFil;
};

static int restorePayload(const RestoreRecs& r, uint8_t** out_pay, uint16_t* out_len) {
  const uint16_t plen = (uint16_t)(LS_RESTORE_OFF_RECORDS +
      (r.needVen ? LS_VENDOR_RECORD_BYTES : 0) +
      (r.needFil ? LS_FILAMENT_RECORD_BYTES : 0) + LS_SPOOL_RECORD_BYTES);
  uint8_t* pay = (uint8_t*)malloc(plen);
  if (!pay) return -1;
  pay[LS_RESTORE_OFF_FLAGS] = (r.needVen ? LS_RESTORE_FLAG_VENDOR : 0) |
                              (r.needFil ? LS_RESTORE_FLAG_FILAMENT : 0);
  lsPutU32(pay + LS_RESTORE_OFF_VENDOR_SEQ, r.vseq);
  lsPutU32(pay + LS_RESTORE_OFF_FIL_SEQ, r.fseq);
  size_t pos = LS_RESTORE_OFF_RECORDS;
  if (r.needVen) {
    if (lsVendorEncode(*r.ven, pay + pos, LS_VENDOR_RECORD_BYTES) != LS_OK) { free(pay); return -1; }
    pos += LS_VENDOR_RECORD_BYTES;
  }
  if (r.needFil) {
    if (lsFilamentEncode(*r.fil, pay + pos, LS_FILAMENT_RECORD_BYTES) != LS_OK) { free(pay); return -1; }
    pos += LS_FILAMENT_RECORD_BYTES;
  }
  if (lsSpoolEncode(*r.sp, pay + pos, LS_SPOOL_RECORD_BYTES) != LS_OK) { free(pay); return -1; }
  *out_pay = pay;
  *out_len = plen;
  return 0;
}

struct RestorePlan {
  int idx;
  uint32_t seq;
  uint8_t* pay;
  uint16_t plen;
};

static int restorePrepare(LsStorage* dev, uint32_t id, RestorePlan* plan,
                          char* out, size_t n) {
  LsStore* store = dev->store;
  const int idx = lsArchiveFindByNumber(dev->archive, id);
  if (idx < 0) return archErr(out, n, 404, "", "not archived");
  LsSpoolRec sp = {}; LsFilamentRec fil = {}; LsVendorRec ven = {};
  if (lsStorageArchiveRead(dev, (uint32_t)idx, sp, fil, ven) != LS_OK)
    return archErr(out, n, 500, "LS-14", "archive read");
  if (!freeSpoolSlot(store)) return archErr(out, n, 422, "LS-09", "400 active spools");
  const bool needFil = fil.id && lsStoreFindFilamentById(store, fil.id) < 0;
  const bool needVen = ven.id && lsStoreFindVendorById(store, ven.id) < 0;
  if (needFil && !freeFilamentSlot(store))
    return archErrField(out, n, "LS-09", "filament limit", "filament_id");
  if (needVen && !freeVendorSlot(store))
    return archErrField(out, n, "LS-09", "vendor limit", "vendor_id");
  if ((needFil && lsStoreKeyTaken(store, fil.ss_key)) ||
      (needVen && lsStoreKeyTaken(store, ven.ss_key)) ||
      lsStoreKeyTaken(store, sp.ss_key))
    return archErr(out, n, 409, "", "key used");
  const uint16_t plen = (uint16_t)(LS_RESTORE_OFF_RECORDS +
      (needVen ? LS_VENDOR_RECORD_BYTES : 0) +
      (needFil ? LS_FILAMENT_RECORD_BYTES : 0) + LS_SPOOL_RECORD_BYTES);
  if (!lsStorageJournalHasRoom(dev, LS_ENTRY_OVERHEAD + plen))
    return archErr(out, n, 503, "LS-05", "buffer full");
  const uint32_t vseq = needVen ? lsStoreNextSeq(store) : 0;
  const uint32_t fseq = needFil ? lsStoreNextSeq(store) : 0;
  const uint32_t seq = lsStoreNextSeq(store);
  sp.rev_seq = seq;
  sp.archived = 0;
  if (needVen) ven.rev_seq = vseq;
  if (needFil) fil.rev_seq = fseq;
  RestoreRecs rr = { &sp, &fil, &ven, vseq, fseq, needVen, needFil };
  if (restorePayload(rr, &plan->pay, &plan->plen))
    return archErr(out, n, 500, "LS-14", "encode");
  plan->idx = idx;
  plan->seq = seq;
  return 0;
}

static int restoreOne(LsStorage* dev, uint32_t id, char* out, size_t n) {
  LsStore* store = dev->store;
  if (lsStoreFindSpoolById(store, id) >= 0) {
    snprintf(out, n, "{\"id\":%u,\"archived\":false}", (unsigned)id);
    return 200;
  }
  RestorePlan plan = {};
  const int pre = restorePrepare(dev, id, &plan, out, n);
  if (pre) return pre;
  const int cc = journalCommit(dev, LS_ENTRY_RESTORE, plan.seq,
                               { plan.pay, plan.plen }, { out, n });
  free(plan.pay);
  if (cc) return cc;
  const int newSlot = lsStoreFindSpoolById(store, id);
  LsSpoolRec rsp = {}; LsFilamentRec rfil = {}; LsVendorRec rven = {};
  if (lsStorageArchiveRead(dev, (uint32_t)plan.idx, rsp, rfil, rven) == LS_OK) {
    if (newSlot >= 0) (void)lsStorageColdWrite(dev, LS_TYPE_SPOOL, (uint32_t)newSlot, &rsp);
    const int nfs = lsStoreFindFilamentById(store, rsp.filament_id);
    if (nfs >= 0) (void)lsStorageColdWrite(dev, LS_TYPE_FILAMENT, (uint32_t)nfs, &rfil);
    const int nvs = lsStoreFindVendorById(store, rfil.vendor_id);
    if (nvs >= 0) (void)lsStorageColdWrite(dev, LS_TYPE_VENDOR, (uint32_t)nvs, &rven);
    char* cbuf = (char*)malloc(3u * LS_COMMENT_BUF_BYTES);
    if (cbuf) {
      char* cptr[3] = { cbuf, cbuf + LS_COMMENT_BUF_BYTES, cbuf + 2u * LS_COMMENT_BUF_BYTES };
      for (uint8_t w = 0; w < 3; w++)
        (void)lsStorageArchiveCommentRead(dev, (uint32_t)plan.idx, w, cptr[w], LS_COMMENT_BUF_BYTES);
      if (newSlot >= 0) (void)lsStorageCommentWriteFor(dev, LS_TYPE_SPOOL, (uint32_t)newSlot, cptr[0]);
      if (nfs >= 0) (void)lsStorageCommentWriteFor(dev, LS_TYPE_FILAMENT, (uint32_t)nfs, cptr[1]);
      if (nvs >= 0) (void)lsStorageCommentWriteFor(dev, LS_TYPE_VENDOR, (uint32_t)nvs, cptr[2]);
      free(cbuf);
    }
  }
  if (lsStorageArchiveRemove(dev, (uint32_t)plan.idx) != LS_OK) {
    (void)lsArchiveReconcile(dev);
    return archErr(out, n, 500, "LS-14", "archive remove");
  }
  LsSpoolRec sp;
  if (lsStoreGetSpool(store, lsStoreFindSpoolById(store, id), sp) != LS_OK)
    sp.ss_key[0] = '\0';
  addHistory(dev, sp.ss_key, plan.seq, LS_HIST_RESTORED);
  // Tags stay in the common table keyed by the spool id while archived, so
  // restoring cannot conflict with another owner; tag_conflict stays false
  // for compatibility with the original restore response.
  const uint16_t liveTags = lsStoreTagCountForOwner(store, LS_TYPE_SPOOL, id);
  snprintf(out, n,
           "{\"id\":%u,\"archived\":false,\"tag_conflict\":false,\"tag_count\":%u}",
           (unsigned)id, (unsigned)liveTags);
  return 200;
}

static int deleteArchivedOne(LsStorage* dev, uint32_t id, char* out, size_t n) {
  const int idx = lsArchiveFindByNumber(dev->archive, id);
  if (idx < 0) return archErr(out, n, 404, "", "not found");
  if (!lsStorageJournalHasRoom(dev, LS_ENTRY_OVERHEAD + 13))
    return archErr(out, n, 503, "LS-05", "buffer full");
  char key[LS_KEY_CHARS + 1u];
  lsArchiveIndexEntryKey(&dev->archive->entries[idx], key);
  const uint32_t seq = lsStoreNextSeq(dev->store);
  uint8_t pay[13];
  pay[0] = LS_TYPE_SPOOL;
  memcpy(pay + 1, key, LS_KEY_CHARS);
  lsPutU32(pay + 9, id);
  const int cc = journalCommit(dev, LS_ENTRY_DELETE_KEY, seq, { pay, 13 }, { out, n });
  if (cc) return cc;
  if (lsStorageArchiveRemove(dev, (uint32_t)idx) != LS_OK) {
    (void)lsArchiveReconcile(dev);
    return archErr(out, n, 500, "LS-14", "archive remove");
  }
  snprintf(out, n, "{}");
  return 200;
}

int lsArchiveOp(LsStorage* dev, uint32_t id, uint8_t op, char* out, size_t n) {
  if (!dev || !dev->store || !dev->archive || !out || n < 16) return 503;
  if (op == 1) return archiveOne(dev, id, out, n);
  if (op == 2) return restoreOne(dev, id, out, n);
  if (op == 3) return deleteArchivedOne(dev, id, out, n);
  return archErr(out, n, 400, "", "op");
}

bool lsArchiveExportJson(void* devp, LsExportSink sink, void* sink_ctx) {
  LsStorage* dev = (LsStorage*)devp;
  if (!dev || !dev->archive || !dev->store) return true;
  char* buf = (char*)malloc(4096);
  char* cbuf = (char*)malloc(3u * LS_COMMENT_BUF_BYTES);
  if (!buf || !cbuf) { free(buf); free(cbuf); return false; }
  const LsArchiveIndex* arch = dev->archive;
  bool first = true;
  bool ok = true;
  for (uint32_t i = 0; i < arch->count && ok; i++) {
    LsSpoolRec sp; LsFilamentRec fil; LsVendorRec ven;
    if (lsStorageArchiveRead(dev, i, sp, fil, ven) != LS_OK) continue;
    char* cptr[3] = { cbuf, cbuf + LS_COMMENT_BUF_BYTES, cbuf + 2u * LS_COMMENT_BUF_BYTES };
    for (uint8_t w = 0; w < 3; w++) cptr[w][0] = '\0';
    for (uint8_t w = 0; w < 3; w++)
      (void)lsStorageArchiveCommentRead(dev, i, w, cptr[w], LS_COMMENT_BUF_BYTES);
    Jw w;
    jwInit(&w, buf, 4096);
    sp.archived = 1;
    LsJsonCtx jc = { dev->store, nullptr, cptr[0], cptr[1], cptr[2] };
    jwSpool(&w, sp, fil.id ? &fil : nullptr, ven.id ? &ven : nullptr, &jc);
    if (!w.ok) { ok = false; break; }
    if (!first && !sink(sink_ctx, ",", 1)) { ok = false; break; }
    first = false;
    if (!sink(sink_ctx, buf, w.pos)) { ok = false; break; }
  }
  free(buf);
  free(cbuf);
  return ok;
}

static bool sameArchiveEntry(const LsArchiveIndexEntry& a, const LsArchiveIndexEntry& b) {
  char ka[LS_KEY_CHARS + 1u], kb[LS_KEY_CHARS + 1u];
  lsArchiveIndexEntryKey(&a, ka);
  lsArchiveIndexEntryKey(&b, kb);
  return a.spool_id == b.spool_id || strncmp(ka, kb, LS_KEY_CHARS) == 0;
}

static bool markDeletes(const LsStore* st, const LsArchiveIndexEntry& ae) {
  for (uint16_t j = 0; j < st->marks_count; j++) {
    const LsDeleteMark& m = st->marks[(st->marks_head + j) % LS_DELETE_MARKS];
    if (m.type != LS_TYPE_SPOOL || m.seq <= ae.rev_seq) continue;
    if (lsArchiveIndexEntryKeyIs(&ae, m.ss_key)) return true;
  }
  return false;
}

// Repairs what a power cut during archive add/remove/restore/delete can leave:
// a torn index entry (CRC), duplicates, a deletion mark newer than the archive
// entry, and the same spool in the active store and the archive (the newer
// rev_seq wins). Returns true when something changed.
bool lsArchiveReconcile(LsStorage* dev) {
  if (!dev || !dev->store || !dev->archive) return false;
  LsArchiveIndex* arch = dev->archive;
  LsStore* store = dev->store;
  bool changed = false;
  for (uint32_t i = 0; i < arch->count; ) {
    if (!lsArchiveIndexEntryValid(&arch->entries[i])) {
      if (lsStorageArchiveRemove(dev, i) == LS_OK) { changed = true; continue; }
      i++;
    } else i++;
  }
  for (uint32_t i = 0; i < arch->count; i++) {
    for (uint32_t j = i + 1; j < arch->count; ) {
      if (sameArchiveEntry(arch->entries[i], arch->entries[j]) &&
          lsStorageArchiveRemove(dev, j) == LS_OK) { changed = true; continue; }
      j++;
    }
  }
  for (uint32_t i = 0; i < arch->count; ) {
    if (markDeletes(store, arch->entries[i]) &&
        lsStorageArchiveRemove(dev, i) == LS_OK) { changed = true; continue; }
    i++;
  }
  for (uint32_t i = 0; i < arch->count; ) {
    const LsArchiveIndexEntry ae = arch->entries[i];
    const int slot = lsStoreFindSpoolById(store, ae.spool_id);
    if (slot < 0) { i++; continue; }
    LsSpoolRec sp;
    if (lsStoreGetSpool(store, slot, sp) != LS_OK) { i++; continue; }
    if (sp.rev_seq > ae.rev_seq) {
      if (lsStorageArchiveRemove(dev, i) == LS_OK) { changed = true; continue; }
      i++;
    } else {
      (void)lsStoreUnslotSpool(store, ae.spool_id);
      if (ae.rev_seq > store->seq) store->seq = ae.rev_seq;
      changed = true;
      i++;
    }
  }
  if (changed) dev->force_write = 1;
  return changed;
}

bool lsArchiveTestCorruptStands(LsStorage* dev) {
  if (!dev || !dev->io || !dev->io->file_write) return false;
  uint8_t bad[8] = { 0 };
  const bool a = dev->io->file_write(dev->io->ctx, LS_PATH_STATE_A, 0, bad, sizeof(bad));
  const bool b = dev->io->file_write(dev->io->ctx, LS_PATH_STATE_B, 0, bad, sizeof(bad));
  return a && b;
}
