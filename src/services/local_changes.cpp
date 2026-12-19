#include "services/local_changes.h"

#include <stdio.h>
#include <string.h>

struct LsPick {
  uint32_t cursor;
  bool found;
  uint32_t seq;
  uint8_t type;
  uint8_t kind;  // 0 record, 1 archive, 2 deletion mark
  int slot;
};

static void pickRecord(const uint8_t* rec, uint8_t type, bool archived, int slot, LsPick* p) {
  const uint32_t rev = lsRecordRevSeq(rec);
  if (rev <= p->cursor) return;
  if (p->found && rev >= p->seq) return;
  p->seq = rev;
  p->type = type;
  p->kind = archived ? 1 : 0;
  p->slot = slot;
  p->found = true;
}

static void scanRecords(const LsStore* st, LsPick* p) {
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++)
    pickRecord(&st->spools[i][0], LS_TYPE_SPOOL, false, (int)i, p);
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++)
    pickRecord(&st->filaments[i][0], LS_TYPE_FILAMENT, false, (int)i, p);
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++)
    pickRecord(&st->vendors[i][0], LS_TYPE_VENDOR, false, (int)i, p);
}

static void scanArchive(const LsArchiveIndex* arch, LsPick* p) {
  if (!arch) return;
  for (uint32_t i = 0; i < arch->count; i++) {
    const uint32_t rev = arch->entries[i].rev_seq;
    if (rev <= p->cursor) continue;
    if (p->found && rev >= p->seq) continue;
    p->seq = rev;
    p->type = LS_TYPE_SPOOL;
    p->kind = 1;
    p->slot = (int)i;
    p->found = true;
  }
}

static void scanMarks(const LsStore* st, LsPick* p) {
  for (uint16_t j = 0; j < st->marks_count; j++) {
    const LsDeleteMark& m = st->marks[(st->marks_head + j) % LS_DELETE_MARKS];
    if (m.seq <= p->cursor) continue;
    if (p->found && m.seq >= p->seq) continue;
    p->seq = m.seq;
    p->type = m.type;
    p->kind = 2;
    p->slot = -1;
    p->found = true;
  }
}

static void fillChange(const LsStore* st, const LsArchiveIndex* arch, const LsPick& p,
                       LsChange* out) {
  memset(out, 0, sizeof(*out));
  out->seq = p.seq;
  out->type = p.type;
  out->del = p.kind == 2;
  out->archived = p.kind == 1;
  if (p.kind == 2) {
    for (uint16_t j = 0; j < st->marks_count; j++) {
      const LsDeleteMark& m = st->marks[(st->marks_head + j) % LS_DELETE_MARKS];
      if (m.seq == p.seq && m.type == p.type) {
        memcpy(out->key, m.ss_key, LS_KEY_CHARS);
        return;
      }
    }
  } else if (p.kind == 1) {
    if (!arch || p.slot < 0 || (uint32_t)p.slot >= arch->count) return;
    const LsArchiveIndexEntry& ae = arch->entries[p.slot];
    out->id = ae.spool_id;
    char k[LS_KEY_CHARS + 1u];
    lsArchiveIndexEntryKey(&ae, k);
    memcpy(out->key, k, LS_KEY_CHARS);
    out->key[LS_KEY_CHARS] = '\0';
  } else if (p.type == LS_TYPE_SPOOL) {
    LsSpoolRec r; (void)lsStoreGetSpool(st, p.slot, r);
    out->id = r.id; snprintf(out->key, sizeof(out->key), "%s", r.ss_key);
  } else if (p.type == LS_TYPE_FILAMENT) {
    LsFilamentRec r; (void)lsStoreGetFilament(st, p.slot, r);
    out->id = r.id; snprintf(out->key, sizeof(out->key), "%s", r.ss_key);
  } else {
    LsVendorRec r; (void)lsStoreGetVendor(st, p.slot, r);
    out->id = r.id; snprintf(out->key, sizeof(out->key), "%s", r.ss_key);
  }
}

bool lsStoreNextChange(const LsStore* st, const LsArchiveIndex* arch,
                       uint32_t cursor, LsChange* out) {
  if (!st || !out) return false;
  LsPick p = {};
  p.cursor = cursor;
  scanRecords(st, &p);
  scanArchive(arch, &p);
  scanMarks(st, &p);
  if (!p.found) return false;
  fillChange(st, arch, p, out);
  return true;
}
