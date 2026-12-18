#include "services/local_store.h"

#include <string.h>

#include "services/local_store_internal.h"

// ------------------------------------------------------------
//  Store basics
// ------------------------------------------------------------

void lsStoreInit(LsStore* s, const char* inventory_id, uint32_t start_seq) {
  if (!s) return;
  memset(s, 0, sizeof(*s));
  if (inventory_id) lsUtf8Copy(s->inventory_id, sizeof(s->inventory_id), inventory_id);
  s->seq = start_seq;
  s->spool_number_max = 0;
}

uint32_t lsStoreNextSeq(LsStore* s) {
  if (!s) return 0;
  s->seq++;
  if (s->seq == 0) s->seq = 1;
  return s->seq;
}

uint32_t lsStoreNextSpoolNumber(LsStore* s) {
  if (!s) return 0;
  s->spool_number_max++;
  if (s->spool_number_max == 0) s->spool_number_max = 1;
  return s->spool_number_max;
}

void lsStoreNoteSpoolNumber(LsStore* s, uint32_t number) {
  if (s && number > s->spool_number_max) s->spool_number_max = number;
}

static int freeSlot(const uint8_t* base, size_t rec_size, uint32_t max) {
  for (uint32_t i = 0; i < max; i++) {
    if (lsRecordEmpty(base + (size_t)i * rec_size)) return (int)i;
  }
  return -1;
}

static bool keyUsedIn(const uint8_t* base, size_t rec_size, uint32_t max, const char* key) {
  char k[LS_KEY_CHARS + 1u];
  for (uint32_t i = 0; i < max; i++) {
    const uint8_t* rec = base + (size_t)i * rec_size;
    if (lsRecordEmpty(rec)) continue;
    lsRecordKey(rec, k);
    if (strncmp(k, key, LS_KEY_CHARS) == 0) return true;
  }
  return false;
}

bool lsStoreKeyTaken(const LsStore* s, const char* key) {
  if (!s || !key || strlen(key) != LS_KEY_CHARS) return false;
  return keyUsedIn(&s->vendors[0][0], LS_VENDOR_RECORD_BYTES, LS_MAX_VENDORS, key) ||
         keyUsedIn(&s->filaments[0][0], LS_FILAMENT_RECORD_BYTES, LS_MAX_FILAMENTS, key) ||
         keyUsedIn(&s->spools[0][0], LS_SPOOL_RECORD_BYTES, LS_MAX_ACTIVE_SPOOLS, key);
}

// ------------------------------------------------------------
//  Adding records
// ------------------------------------------------------------

LsStatus lsStoreAddVendor(LsStore* s, const LsVendorRec& rec) {
  if (!s || !lsKeyValid(rec.ss_key)) return LS_ERR_BAD_ARG;
  const int existing = lsStoreFindVendorById(s, rec.id);
  if (existing >= 0) return LS_ERR_DUPLICATE;
  if (lsStoreKeyTaken(s, rec.ss_key)) return LS_ERR_DUPLICATE;
  const int slot = freeSlot(&s->vendors[0][0], LS_VENDOR_RECORD_BYTES, LS_MAX_VENDORS);
  if (slot < 0) return LS_ERR_LIMIT;
  const LsStatus st = lsVendorEncode(rec, s->vendors[slot], LS_VENDOR_RECORD_BYTES);
  return st;
}

LsStatus lsStoreAddFilament(LsStore* s, const LsFilamentRec& rec) {
  if (!s || !lsKeyValid(rec.ss_key)) return LS_ERR_BAD_ARG;
  if (lsStoreFindFilamentById(s, rec.id) >= 0) return LS_ERR_DUPLICATE;
  if (lsStoreKeyTaken(s, rec.ss_key)) return LS_ERR_DUPLICATE;
  const int slot = freeSlot(&s->filaments[0][0], LS_FILAMENT_RECORD_BYTES, LS_MAX_FILAMENTS);
  if (slot < 0) return LS_ERR_LIMIT;
  return lsFilamentEncode(rec, s->filaments[slot], LS_FILAMENT_RECORD_BYTES);
}

LsStatus lsStoreAddSpool(LsStore* s, const LsSpoolRec& rec) {
  if (!s || !lsKeyValid(rec.ss_key)) return LS_ERR_BAD_ARG;
  if (lsStoreFindSpoolById(s, rec.id) >= 0) return LS_ERR_DUPLICATE;
  if (lsStoreKeyTaken(s, rec.ss_key)) return LS_ERR_DUPLICATE;
  const int slot = freeSlot(&s->spools[0][0], LS_SPOOL_RECORD_BYTES, LS_MAX_ACTIVE_SPOOLS);
  if (slot < 0) return LS_ERR_LIMIT;  // LS-09: 400 active spools
  const LsStatus st = lsSpoolEncode(rec, s->spools[slot], LS_SPOOL_RECORD_BYTES);
  if (st == LS_OK) lsStoreNoteSpoolNumber(s, rec.id);
  return st;
}

LsStatus lsStoreAddFieldDef(LsStore* s, const LsFieldDef& rec) {
  if (!s || !rec.key[0]) return LS_ERR_BAD_ARG;
  if (lsStoreFindFieldDef(s, rec.target, rec.key) >= 0) return LS_ERR_DUPLICATE;
  const int slot = freeSlot(&s->field_defs[0][0], LS_FIELD_DEF_RECORD_BYTES, LS_MAX_FIELD_DEFS);
  if (slot < 0) return LS_ERR_LIMIT;
  return lsFieldDefEncode(rec, s->field_defs[slot], LS_FIELD_DEF_RECORD_BYTES);
}

// ------------------------------------------------------------
//  Finding and reading records
// ------------------------------------------------------------

static int findById(const uint8_t* base, size_t rec_size, uint32_t max, uint32_t id) {
  for (uint32_t i = 0; i < max; i++) {
    const uint8_t* rec = base + (size_t)i * rec_size;
    if (!lsRecordEmpty(rec) && lsRecordId(rec) == id) return (int)i;
  }
  return -1;
}

int lsStoreFindSpoolById(const LsStore* s, uint32_t id) {
  return s ? findById(&s->spools[0][0], LS_SPOOL_RECORD_BYTES, LS_MAX_ACTIVE_SPOOLS, id) : -1;
}

int lsStoreFindVendorById(const LsStore* s, uint32_t id) {
  return s ? findById(&s->vendors[0][0], LS_VENDOR_RECORD_BYTES, LS_MAX_VENDORS, id) : -1;
}

int lsStoreFindFilamentById(const LsStore* s, uint32_t id) {
  return s ? findById(&s->filaments[0][0], LS_FILAMENT_RECORD_BYTES, LS_MAX_FILAMENTS, id) : -1;
}

int lsStoreFindSpoolByNumber(const LsStore* s, uint32_t number) {
  if (!s) return -1;
  const int current = lsStoreFindSpoolById(s, number);
  if (current >= 0) return current;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    const uint8_t* rec = s->spools[i];
    if (lsRecordEmpty(rec)) continue;
    LsSpoolRec sp;
    if (lsSpoolDecode(rec, LS_SPOOL_RECORD_BYTES, sp) != LS_OK) continue;
    for (uint8_t k = 0; k < sp.old_id_count && k < LS_MAX_OLD_IDS; k++) {
      if (sp.old_ids[k] == number) return (int)i;
    }
  }
  return -1;
}

static bool tagMatches(const char* stored, uint8_t qlen, const uint8_t* q) {
  uint8_t t[LS_UID_PACK_BYTES];
  const uint8_t tlen = lsUidPack(stored, t);
  return tlen != 0 && tlen == qlen && memcmp(t, q, qlen) == 0;
}
// Raw spool layout from lsSpoolEncode: tag_count at 61, tag uid at 63.
int lsStoreFindSpoolByTag(const LsStore* s, const char* uid) {
  if (!s) return -1;
  uint8_t q[LS_UID_PACK_BYTES];
  const uint8_t qlen = lsUidPack(uid, q);
  if (!qlen) return -1;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    const uint8_t* rec = s->spools[i];
    if (lsRecordEmpty(rec) || rec[LS_REC_OFF_TYPE] != LS_TYPE_SPOOL) continue;
    const uint8_t tc = rec[61] > LS_MAX_TAGS_PER_SPOOL ? LS_MAX_TAGS_PER_SPOOL : rec[61];
    for (uint8_t k = 0; k < tc; k++) {
      char stored[LS_TAG_UID_CHARS];
      memcpy(stored, rec + 63 + (size_t)k * (1 + LS_TAG_UID_CHARS), LS_UID_CHARS_MAX + 1);
      if (tagMatches(stored, qlen, q)) return (int)i;
    }
  }
  return -1;
}
int lsStoreFindFieldDef(const LsStore* s, uint8_t target, const char* key) {
  if (!s || !key) return -1;
  for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
    const uint8_t* rec = s->field_defs[i];
    if (lsRecordEmpty(rec)) continue;
    LsFieldDef fd;
    if (lsFieldDefDecode(rec, LS_FIELD_DEF_RECORD_BYTES, fd) != LS_OK) continue;
    if (fd.target == target && strcmp(fd.key, key) == 0) return (int)i;
  }
  return -1;
}

LsStatus lsStoreGetSpool(const LsStore* s, int slot, LsSpoolRec& out) {
  if (!s || slot < 0 || (uint32_t)slot >= LS_MAX_ACTIVE_SPOOLS) return LS_ERR_BAD_ARG;
  return lsSpoolDecode(s->spools[slot], LS_SPOOL_RECORD_BYTES, out);
}

LsStatus lsStoreGetFilament(const LsStore* s, int slot, LsFilamentRec& out) {
  if (!s || slot < 0 || (uint32_t)slot >= LS_MAX_FILAMENTS) return LS_ERR_BAD_ARG;
  return lsFilamentDecode(s->filaments[slot], LS_FILAMENT_RECORD_BYTES, out);
}

LsStatus lsStoreGetVendor(const LsStore* s, int slot, LsVendorRec& out) {
  if (!s || slot < 0 || (uint32_t)slot >= LS_MAX_VENDORS) return LS_ERR_BAD_ARG;
  return lsVendorDecode(s->vendors[slot], LS_VENDOR_RECORD_BYTES, out);
}

LsStatus lsStoreGetFieldDef(const LsStore* s, int slot, LsFieldDef& out) {
  if (!s || slot < 0 || (uint32_t)slot >= LS_MAX_FIELD_DEFS) return LS_ERR_BAD_ARG;
  return lsFieldDefDecode(s->field_defs[slot], LS_FIELD_DEF_RECORD_BYTES, out);
}

LsStatus lsStoreFindSpoolRec(const LsStore* s, uint32_t id, LsSpoolRec& out) {
  const int slot = lsStoreFindSpoolById(s, id);
  if (slot < 0) return LS_ERR_NOT_FOUND;
  return lsStoreGetSpool(s, slot, out);
}

// ------------------------------------------------------------
//  Applying field patches
// ------------------------------------------------------------

static bool tlvNext(LsR* r, uint8_t* fid, const uint8_t** val, uint16_t* len) {
  *fid = lsRU8(r);
  (void)lsRU8(r);
  const uint16_t l = lsRU16(r);
  if (!r->ok || r->pos + l > r->cap) return false;
  *val = r->p + r->pos;
  *len = l;
  r->pos += l;
  return true;
}

static bool getF32(const uint8_t* v, uint16_t len, float* out) {
  if (len != 4) return false;
  const uint32_t u = lsGetU32(v);
  memcpy(out, &u, sizeof(*out));
  return true;
}

static bool getU32(const uint8_t* v, uint16_t len, uint32_t* out) {
  if (len != 4) return false;
  *out = lsGetU32(v);
  return true;
}

static bool getI16(const uint8_t* v, uint16_t len, int16_t* out) {
  if (len != 2) return false;
  *out = (int16_t)lsGetU16(v);
  return true;
}

static void setStr(char* dst, size_t dst_size, const uint8_t* v, uint16_t len) {
  char tmp[258];
  const size_t n = len < sizeof(tmp) - 1 ? len : sizeof(tmp) - 1;
  memcpy(tmp, v, n);
  tmp[n] = '\0';
  lsUtf8Copy(dst, dst_size, tmp);
}

static bool applyExtraBlob(LsExtra* e, const uint8_t* v, uint16_t len) {
  if (len < 1) return false;
  const uint8_t n = v[0];
  if (n > LS_EXTRA_BYTES || (uint16_t)(1 + n) != len) return false;
  lsExtraClear(e);
  memcpy(e->data, v + 1, n);
  e->len = n;
  return true;
}

static bool applyTagsBlob(LsSpoolRec* r, const uint8_t* v, uint16_t len) {
  if (len < 1) return false;
  const uint8_t n = v[0];
  if (n > LS_MAX_TAGS_PER_SPOOL) return false;
  LsSpoolRec tmp = *r;
  tmp.tag_count = n;
  size_t pos = 1;
  for (uint8_t i = 0; i < n; i++) {
    if (pos + 2 > len) return false;
    tmp.tags[i].format = v[pos++];
    const uint8_t ul = v[pos++];
    if (pos + ul > len || ul >= LS_TAG_UID_CHARS) return false;
    memcpy(tmp.tags[i].uid, v + pos, ul);
    tmp.tags[i].uid[ul] = '\0';
    pos += ul;
  }
  if (pos != len) return false;
  *r = tmp;
  return true;
}

static bool applyOldIdsBlob(LsSpoolRec* r, const uint8_t* v, uint16_t len) {
  if (len < 1) return false;
  const uint8_t n = v[0];
  if (n > LS_MAX_OLD_IDS || len != (uint16_t)(1 + 4 * n)) return false;
  r->old_id_count = n;
  for (uint8_t i = 0; i < n; i++) r->old_ids[i] = lsGetU32(v + 1 + 4 * i);
  return true;
}

static LsStatus applyVendorTlv(LsVendorRec* r, uint8_t fid, const uint8_t* v, uint16_t len) {
  switch (fid) {
    case LS_FID_UPDATED_AT: return getU32(v, len, &r->updated_at) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_NAME: setStr(r->name, sizeof(r->name), v, len); return LS_OK;
    case LS_FID_VALID: return getU32(v, len, &r->valid) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_EMPTY_SPOOL_WEIGHT:
      return getF32(v, len, &r->empty_spool_weight) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_EXTRA: return applyExtraBlob(&r->extra, v, len) ? LS_OK : LS_ERR_CORRUPT;
    default: return LS_ERR_CORRUPT;
  }
}

static LsStatus applyFilamentTlv(LsFilamentRec* r, uint8_t fid, const uint8_t* v, uint16_t len) {
  switch (fid) {
    case LS_FID_UPDATED_AT: return getU32(v, len, &r->updated_at) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_MATERIAL: setStr(r->material, sizeof(r->material), v, len); return LS_OK;
    case LS_FID_NAME: setStr(r->name, sizeof(r->name), v, len); return LS_OK;
    case LS_FID_ARTICLE_NUMBER: setStr(r->article_number, sizeof(r->article_number), v, len); return LS_OK;
    case LS_FID_EXTERNAL_ID: setStr(r->external_id, sizeof(r->external_id), v, len); return LS_OK;
    case LS_FID_COLOR_HEX: setStr(r->color_hex, sizeof(r->color_hex), v, len); return LS_OK;
    case LS_FID_MULTI_COLOR_HEXES: setStr(r->multi_color_hexes, sizeof(r->multi_color_hexes), v, len); return LS_OK;
    case LS_FID_MULTI_COLOR_DIRECTION: setStr(r->multi_color_direction, sizeof(r->multi_color_direction), v, len); return LS_OK;
    case LS_FID_VALID: return getU32(v, len, &r->valid) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_VENDOR_ID: return getU32(v, len, &r->vendor_id) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_PRICE: return getF32(v, len, &r->price) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_DENSITY: return getF32(v, len, &r->density) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_DIAMETER: return getF32(v, len, &r->diameter) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_WEIGHT: return getF32(v, len, &r->weight) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_FIL_SPOOL_WEIGHT: return getF32(v, len, &r->spool_weight) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_EXTRUDER_TEMP: return getI16(v, len, &r->extruder_temp) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_BED_TEMP: return getI16(v, len, &r->bed_temp) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_EXTRA: return applyExtraBlob(&r->extra, v, len) ? LS_OK : LS_ERR_CORRUPT;
    default: return LS_ERR_CORRUPT;
  }
}

static LsStatus applySpoolTlv(LsSpoolRec* r, uint8_t fid, const uint8_t* v, uint16_t len) {
  switch (fid) {
    case LS_FID_UPDATED_AT: return getU32(v, len, &r->updated_at) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_VALID: return getU32(v, len, &r->valid) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_FILAMENT_ID: return getU32(v, len, &r->filament_id) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_REMAINING_WEIGHT: return getF32(v, len, &r->remaining_weight) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_INITIAL_WEIGHT: return getF32(v, len, &r->initial_weight) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_SPOOL_WEIGHT: return getF32(v, len, &r->spool_weight) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_REGISTERED: return getU32(v, len, &r->registered) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_FIRST_USED: return getU32(v, len, &r->first_used) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_LAST_USED: return getU32(v, len, &r->last_used) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_ARCHIVED:
      if (len != 1) return LS_ERR_CORRUPT;
      r->archived = v[0] ? 1 : 0;
      return LS_OK;
    case LS_FID_LOCATION: setStr(r->location, sizeof(r->location), v, len); return LS_OK;
    case LS_FID_LOT_NR: setStr(r->lot_nr, sizeof(r->lot_nr), v, len); return LS_OK;
    case LS_FID_TAGS: return applyTagsBlob(r, v, len) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_OLD_IDS: return applyOldIdsBlob(r, v, len) ? LS_OK : LS_ERR_CORRUPT;
    case LS_FID_EXTRA: return applyExtraBlob(&r->extra, v, len) ? LS_OK : LS_ERR_CORRUPT;
    default: return LS_ERR_CORRUPT;
  }
}

static LsStatus applyFieldList(const LsEntryView& view, uint16_t expected,
                               LsVendorRec* vr, LsFilamentRec* fr, LsSpoolRec* sr) {
  LsR r;
  lsRInit(&r, view.payload, view.payload_len, 7);
  uint16_t seen = 0;
  while (r.pos < r.cap) {
    uint8_t fid;
    const uint8_t* val;
    uint16_t len;
    if (!tlvNext(&r, &fid, &val, &len)) return LS_ERR_CORRUPT;
    LsStatus st;
    if (vr) st = applyVendorTlv(vr, fid, val, len);
    else if (fr) st = applyFilamentTlv(fr, fid, val, len);
    else st = applySpoolTlv(sr, fid, val, len);
    if (st != LS_OK) return st;
    seen++;
  }
  if (!r.ok || seen != expected) return LS_ERR_CORRUPT;
  return LS_OK;
}

static LsStatus applyFieldsEntry(LsStore* s, const LsEntryView& view) {
  if (view.payload_len < 7) return LS_ERR_CORRUPT;
  const uint8_t target = view.payload[0];
  const uint32_t id = lsGetU32(view.payload + 1);
  const uint16_t count = lsGetU16(view.payload + 5);
  // An entry older than the highest seq already applied, naming a record
  // that is gone, is a replay of a change that the delete superseded.
  if (target == LS_TYPE_VENDOR) {
    const int slot = lsStoreFindVendorById(s, id);
    if (slot < 0) return view.seq < s->seq ? LS_OK : LS_ERR_NOT_FOUND;
    LsVendorRec rec;
    LsStatus st = lsStoreGetVendor(s, slot, rec);
    if (st == LS_OK && view.seq < rec.rev_seq) return LS_OK;  // stale replay
    if (st == LS_OK) st = applyFieldList(view, count, &rec, nullptr, nullptr);
    if (st != LS_OK) return st;
    if (count) rec.rev_seq = view.seq;
    return lsVendorEncode(rec, s->vendors[slot], LS_VENDOR_RECORD_BYTES);
  }
  if (target == LS_TYPE_FILAMENT) {
    const int slot = lsStoreFindFilamentById(s, id);
    if (slot < 0) return view.seq < s->seq ? LS_OK : LS_ERR_NOT_FOUND;
    LsFilamentRec rec;
    LsStatus st = lsStoreGetFilament(s, slot, rec);
    if (st == LS_OK && view.seq < rec.rev_seq) return LS_OK;  // stale replay
    if (st == LS_OK) st = applyFieldList(view, count, nullptr, &rec, nullptr);
    if (st != LS_OK) return st;
    if (count) rec.rev_seq = view.seq;
    return lsFilamentEncode(rec, s->filaments[slot], LS_FILAMENT_RECORD_BYTES);
  }
  if (target == LS_TYPE_SPOOL) {
    const int slot = lsStoreFindSpoolById(s, id);
    if (slot < 0) return view.seq < s->seq ? LS_OK : LS_ERR_NOT_FOUND;
    LsSpoolRec rec;
    LsStatus st = lsStoreGetSpool(s, slot, rec);
    if (st == LS_OK && view.seq < rec.rev_seq) return LS_OK;  // stale replay
    if (st == LS_OK) st = applyFieldList(view, count, nullptr, nullptr, &rec);
    if (st != LS_OK) return st;
    if (count) rec.rev_seq = view.seq;
    st = lsSpoolEncode(rec, s->spools[slot], LS_SPOOL_RECORD_BYTES);
    if (st == LS_OK) lsStoreNoteSpoolNumber(s, rec.id);
    return st;
  }
  return LS_ERR_BAD_ARG;
}

// ------------------------------------------------------------
//  Deletion marks, acks and whole-record entries
// ------------------------------------------------------------

static void markAdd(LsStore* s, uint8_t type, const char* key, uint32_t seq) {
  LsDeleteMark m;
  memset(&m, 0, sizeof(m));
  for (size_t i = 0; i < LS_KEY_CHARS && key && key[i]; i++) m.ss_key[i] = key[i];
  m.type = type;
  m.seq = seq;
  uint32_t idx;
  if (s->marks_count == LS_DELETE_MARKS) {
    idx = s->marks_head;
    if (s->marks[idx].seq > s->marks_complete_from) s->marks_complete_from = s->marks[idx].seq;
    s->marks[idx] = m;
    s->marks_head = (uint16_t)((s->marks_head + 1u) % LS_DELETE_MARKS);
  } else {
    idx = (uint32_t)((s->marks_head + s->marks_count) % LS_DELETE_MARKS);
    s->marks[idx] = m;
    s->marks_count++;
  }
}

static bool markHas(const LsStore* s, uint8_t type, uint32_t seq) {
  for (uint16_t i = 0; i < s->marks_count; i++) {
    if (s->marks[i].type == type && s->marks[i].seq == seq) return true;
  }
  return false;
}

static bool markHasKeySeq(const LsStore* s, uint8_t type, const char* key, uint32_t seq) {
  for (uint16_t i = 0; i < s->marks_count; i++) {
    const LsDeleteMark* m = &s->marks[i];
    if (m->type == type && m->seq == seq && key &&
        strncmp(m->ss_key, key, LS_KEY_CHARS) == 0) return true;
  }
  return false;
}

// A record deleted at a later seq must not come back when an older create
// entry of the buffer is replayed.
static bool markLaterFor(const LsStore* s, uint8_t type, const char* key, uint32_t seq) {
  for (uint16_t i = 0; i < s->marks_count; i++) {
    const LsDeleteMark* m = &s->marks[i];
    if (m->type == type && m->seq > seq && strncmp(m->ss_key, key, LS_KEY_CHARS) == 0) return true;
  }
  return false;
}

bool lsStoreFullResyncRequired(const LsStore* s, uint32_t since) {
  return s && since < s->marks_complete_from;
}

LsStatus lsStoreSetAck(LsStore* s, uint8_t slot, const char* name, uint32_t ack_seq) {
  if (!s || slot >= LS_CONSUMER_SLOTS) return LS_ERR_BAD_ARG;
  memset(&s->consumers[slot], 0, sizeof(s->consumers[slot]));
  if (name) lsUtf8Copy(s->consumers[slot].name, sizeof(s->consumers[slot].name), name);
  s->consumers[slot].ack_seq = ack_seq;
  return LS_OK;
}

LsStatus lsStoreDeleteRecord(LsStore* s, uint8_t target, uint32_t id, uint32_t seq) {
  if (!s) return LS_ERR_BAD_ARG;
  int slot = -1;
  size_t rec_size = 0;
  uint8_t* base = nullptr;
  if (target == LS_TYPE_VENDOR) {
    slot = lsStoreFindVendorById(s, id);
    rec_size = LS_VENDOR_RECORD_BYTES;
    base = &s->vendors[0][0];
  } else if (target == LS_TYPE_FILAMENT) {
    slot = lsStoreFindFilamentById(s, id);
    rec_size = LS_FILAMENT_RECORD_BYTES;
    base = &s->filaments[0][0];
  } else if (target == LS_TYPE_SPOOL) {
    slot = lsStoreFindSpoolById(s, id);
    rec_size = LS_SPOOL_RECORD_BYTES;
    base = &s->spools[0][0];
  } else {
    return LS_ERR_BAD_ARG;
  }
  if (slot < 0) {
    // Replaying a delete must not fail: the mark of that seq proves it ran.
    return markHas(s, target, seq) ? LS_OK : LS_ERR_NOT_FOUND;
  }
  uint8_t* rec = base + (size_t)slot * rec_size;
  char key[LS_KEY_CHARS + 1u];
  lsRecordKey(rec, key);
  memset(rec, 0, rec_size);
  markAdd(s, target, key, seq);
  if (seq > s->seq) s->seq = seq;
  return LS_OK;
}

LsStatus lsStoreUnslotSpool(LsStore* s, uint32_t id) {
  if (!s) return LS_ERR_BAD_ARG;
  const int slot = lsStoreFindSpoolById(s, id);
  if (slot < 0) return LS_ERR_NOT_FOUND;
  memset(s->spools[slot], 0, LS_SPOOL_RECORD_BYTES);
  return LS_OK;
}

static LsStatus addNewRecord(LsStore* s, const LsEntryView& view, uint8_t target) {
  if (target == LS_TYPE_VENDOR) {
    if (view.payload_len != LS_VENDOR_RECORD_BYTES) return LS_ERR_CORRUPT;
    LsVendorRec r;
    LsStatus st = lsVendorDecode(view.payload, view.payload_len, r);
    if (st != LS_OK) return st;
    const int ex = lsStoreFindVendorById(s, r.id);
    if (ex >= 0) {
      return lsVendorEncode(r, s->vendors[ex], LS_VENDOR_RECORD_BYTES);
    }
    if (markLaterFor(s, LS_TYPE_VENDOR, r.ss_key, view.seq)) return LS_OK;
    if (lsStoreKeyTaken(s, r.ss_key)) return LS_ERR_DUPLICATE;
    const int slot = freeSlot(&s->vendors[0][0], LS_VENDOR_RECORD_BYTES, LS_MAX_VENDORS);
    if (slot < 0) return LS_ERR_LIMIT;
    memcpy(s->vendors[slot], view.payload, LS_VENDOR_RECORD_BYTES);
    return LS_OK;
  }
  if (target == LS_TYPE_FILAMENT) {
    if (view.payload_len != LS_FILAMENT_RECORD_BYTES) return LS_ERR_CORRUPT;
    LsFilamentRec r;
    LsStatus st = lsFilamentDecode(view.payload, view.payload_len, r);
    if (st != LS_OK) return st;
    const int ex = lsStoreFindFilamentById(s, r.id);
    if (ex >= 0) {
      return lsFilamentEncode(r, s->filaments[ex], LS_FILAMENT_RECORD_BYTES);
    }
    if (markLaterFor(s, LS_TYPE_FILAMENT, r.ss_key, view.seq)) return LS_OK;
    if (lsStoreKeyTaken(s, r.ss_key)) return LS_ERR_DUPLICATE;
    const int slot = freeSlot(&s->filaments[0][0], LS_FILAMENT_RECORD_BYTES, LS_MAX_FILAMENTS);
    if (slot < 0) return LS_ERR_LIMIT;
    memcpy(s->filaments[slot], view.payload, LS_FILAMENT_RECORD_BYTES);
    return LS_OK;
  }
  if (target == LS_TYPE_SPOOL) {
    if (view.payload_len != LS_SPOOL_RECORD_BYTES) return LS_ERR_CORRUPT;
    LsSpoolRec r;
    LsStatus st = lsSpoolDecode(view.payload, view.payload_len, r);
    if (st != LS_OK) return st;
    const int ex = lsStoreFindSpoolById(s, r.id);
    if (ex >= 0) {
      st = lsSpoolEncode(r, s->spools[ex], LS_SPOOL_RECORD_BYTES);
      if (st == LS_OK) lsStoreNoteSpoolNumber(s, r.id);
      return st;
    }
    if (markLaterFor(s, LS_TYPE_SPOOL, r.ss_key, view.seq)) return LS_OK;
    if (lsStoreKeyTaken(s, r.ss_key)) return LS_ERR_DUPLICATE;
    const int slot = freeSlot(&s->spools[0][0], LS_SPOOL_RECORD_BYTES, LS_MAX_ACTIVE_SPOOLS);
    if (slot < 0) return LS_ERR_LIMIT;  // LS-09
    memcpy(s->spools[slot], view.payload, LS_SPOOL_RECORD_BYTES);
    lsStoreNoteSpoolNumber(s, r.id);
    return LS_OK;
  }
  if (target == LS_TYPE_FIELD_DEF) {
    if (view.payload_len != LS_FIELD_DEF_RECORD_BYTES) return LS_ERR_CORRUPT;
    LsFieldDef fd;
    LsStatus st = lsFieldDefDecode(view.payload, view.payload_len, fd);
    if (st != LS_OK) return st;
    const int ex = lsStoreFindFieldDef(s, fd.target, fd.key);
    if (ex >= 0) return lsFieldDefEncode(fd, s->field_defs[ex], LS_FIELD_DEF_RECORD_BYTES);
    const int slot = freeSlot(&s->field_defs[0][0], LS_FIELD_DEF_RECORD_BYTES, LS_MAX_FIELD_DEFS);
    if (slot < 0) return LS_ERR_LIMIT;
    memcpy(s->field_defs[slot], view.payload, LS_FIELD_DEF_RECORD_BYTES);
    return LS_OK;
  }
  return LS_ERR_BAD_ARG;
}

// LS_ENTRY_ARCHIVE: frees the active slot without a deletion mark.
static LsStatus applyArchiveEntry(LsStore* s, const LsEntryView& view) {
  if (view.payload_len != 5 || view.payload[0] != LS_TYPE_SPOOL) return LS_ERR_CORRUPT;
  const int slot = lsStoreFindSpoolById(s, lsGetU32(view.payload + 1));
  if (slot < 0) return LS_OK;
  LsSpoolRec rec;
  if (lsStoreGetSpool(s, slot, rec) == LS_OK && rec.rev_seq > view.seq) return LS_OK;
  memset(s->spools[slot], 0, LS_SPOOL_RECORD_BYTES);
  return LS_OK;
}
// LS_ENTRY_RESTORE: optional missing vendor/filament + restored spool, atomic.
static LsStatus applyRestoreEntry(LsStore* s, const LsEntryView& view) {
  const uint8_t* p = view.payload;
  const size_t len = view.payload_len;
  if (len < LS_RESTORE_OFF_RECORDS) return LS_ERR_CORRUPT;
  const uint8_t flags = p[LS_RESTORE_OFF_FLAGS];
  if (flags & ~(LS_RESTORE_FLAG_VENDOR | LS_RESTORE_FLAG_FILAMENT)) return LS_ERR_CORRUPT;
  const uint32_t vseq = lsGetU32(p + LS_RESTORE_OFF_VENDOR_SEQ);
  const uint32_t fseq = lsGetU32(p + LS_RESTORE_OFF_FIL_SEQ);
  size_t pos = LS_RESTORE_OFF_RECORDS;
  LsVendorRec ven = {}; LsFilamentRec fil = {}; LsSpoolRec sp = {};
  const bool haveV = (flags & LS_RESTORE_FLAG_VENDOR) != 0, haveF = (flags & LS_RESTORE_FLAG_FILAMENT) != 0;
  if (haveV) {
    if (len < pos + LS_VENDOR_RECORD_BYTES || lsVendorDecode(p + pos, LS_VENDOR_RECORD_BYTES, ven) != LS_OK) return LS_ERR_CORRUPT;
    pos += LS_VENDOR_RECORD_BYTES;
  }
  if (haveF) {
    if (len < pos + LS_FILAMENT_RECORD_BYTES || lsFilamentDecode(p + pos, LS_FILAMENT_RECORD_BYTES, fil) != LS_OK) return LS_ERR_CORRUPT;
    pos += LS_FILAMENT_RECORD_BYTES;
  }
  if (len != pos + LS_SPOOL_RECORD_BYTES || lsSpoolDecode(p + pos, LS_SPOOL_RECORD_BYTES, sp) != LS_OK)
    return LS_ERR_CORRUPT;
  const int exSpool = lsStoreFindSpoolById(s, sp.id);
  bool replaceSpool = true;
  int sSlot = exSpool;
  if (exSpool >= 0) {
    LsSpoolRec cur;
    // A stand written during the restore may carry the newer spool but still
    // miss the vendor/filament pieces written before the restore (C-11).
    if (lsStoreGetSpool(s, exSpool, cur) == LS_OK && cur.rev_seq >= view.seq) replaceSpool = false;
  }
  const bool addV = haveV && ven.id && lsStoreFindVendorById(s, ven.id) < 0,
             addF = haveF && fil.id && lsStoreFindFilamentById(s, fil.id) < 0;
  int vSlot = -1, fSlot = -1;
  if (addV) {
    if (lsStoreKeyTaken(s, ven.ss_key)) return LS_ERR_DUPLICATE;
    vSlot = freeSlot(&s->vendors[0][0], LS_VENDOR_RECORD_BYTES, LS_MAX_VENDORS);
    if (vSlot < 0) return LS_ERR_LIMIT;
  }
  if (addF) {
    if (lsStoreKeyTaken(s, fil.ss_key)) return LS_ERR_DUPLICATE;
    fSlot = freeSlot(&s->filaments[0][0], LS_FILAMENT_RECORD_BYTES, LS_MAX_FILAMENTS);
    if (fSlot < 0) return LS_ERR_LIMIT;
  }
  if (replaceSpool && sSlot < 0) {
    if (lsStoreKeyTaken(s, sp.ss_key)) return LS_ERR_DUPLICATE;
    sSlot = freeSlot(&s->spools[0][0], LS_SPOOL_RECORD_BYTES, LS_MAX_ACTIVE_SPOOLS);
    if (sSlot < 0) return LS_ERR_LIMIT;
  }
  uint8_t vrec[LS_VENDOR_RECORD_BYTES], frec[LS_FILAMENT_RECORD_BYTES], srec[LS_SPOOL_RECORD_BYTES];
  if (addV) { ven.rev_seq = vseq ? vseq : view.seq; if (lsVendorEncode(ven, vrec, sizeof(vrec)) != LS_OK) return LS_ERR_CORRUPT; }
  if (addF) { fil.rev_seq = fseq ? fseq : view.seq; if (lsFilamentEncode(fil, frec, sizeof(frec)) != LS_OK) return LS_ERR_CORRUPT; }
  if (replaceSpool) { sp.archived = 0; sp.rev_seq = view.seq; if (lsSpoolEncode(sp, srec, sizeof(srec)) != LS_OK) return LS_ERR_CORRUPT; }
  if (addV) memcpy(&s->vendors[vSlot][0], vrec, sizeof(vrec));
  if (addF) memcpy(&s->filaments[fSlot][0], frec, sizeof(frec));
  if (replaceSpool) { memcpy(&s->spools[sSlot][0], srec, sizeof(srec)); lsStoreNoteSpoolNumber(s, sp.id); }
  return LS_OK;
}
// LS_ENTRY_DELETE_KEY: deletion mark for a record no longer in the active store.
static LsStatus applyDeleteKeyEntry(LsStore* s, const LsEntryView& view) {
  if (view.payload_len < 9) return LS_ERR_CORRUPT;
  const uint8_t target = view.payload[0];
  if (target != LS_TYPE_SPOOL && target != LS_TYPE_FILAMENT && target != LS_TYPE_VENDOR) return LS_ERR_BAD_ARG;
  char key[LS_KEY_CHARS + 1u];
  memcpy(key, view.payload + 1, LS_KEY_CHARS); key[LS_KEY_CHARS] = '\0';
  if (!markHasKeySeq(s, target, key, view.seq)) markAdd(s, target, key, view.seq);
  return LS_OK;
}
// Compact new spool: key + FIELDS payload (target/id/count/TLVs).
static LsStatus applyNewSpoolFieldsEntry(LsStore* s, const LsEntryView& view) {
  if (view.payload_len < 15 || view.payload[LS_KEY_CHARS] != LS_TYPE_SPOOL) return LS_ERR_CORRUPT;
  char key[LS_KEY_CHARS + 1u];
  memcpy(key, view.payload, LS_KEY_CHARS); key[LS_KEY_CHARS] = '\0';
  if (!lsKeyValid(key)) return LS_ERR_CORRUPT;
  LsEntryView pv = view;
  pv.payload = view.payload + LS_KEY_CHARS; pv.payload_len = (uint16_t)(view.payload_len - LS_KEY_CHARS);
  LsSpoolRec r = {};
  r.id = lsGetU32(pv.payload + 1); memcpy(r.ss_key, key, LS_KEY_CHARS);
  LsStatus st = applyFieldList(pv, lsGetU16(pv.payload + 5), nullptr, nullptr, &r);
  if (st != LS_OK) return st; r.rev_seq = view.seq;
  const int ex = lsStoreFindSpoolById(s, r.id);
  if (ex >= 0) return lsSpoolEncode(r, s->spools[ex], LS_SPOOL_RECORD_BYTES);
  if (markLaterFor(s, LS_TYPE_SPOOL, key, view.seq)) return LS_OK;
  if (lsStoreKeyTaken(s, key)) return LS_ERR_DUPLICATE;
  const int slot = freeSlot(&s->spools[0][0], LS_SPOOL_RECORD_BYTES, LS_MAX_ACTIVE_SPOOLS);
  if (slot < 0) return LS_ERR_LIMIT;
  st = lsSpoolEncode(r, s->spools[slot], LS_SPOOL_RECORD_BYTES);
  if (st == LS_OK) lsStoreNoteSpoolNumber(s, r.id);
  return st;
}
LsStatus lsStoreApplyEntry(LsStore* s, const uint8_t* entry, size_t len) {
  if (!s) return LS_ERR_BAD_ARG;
  LsEntryView view;
  size_t consumed = 0;
  LsStatus st = lsEntryDecode(entry, len, view, &consumed);
  if (st != LS_OK) return st;
  // An entry of another inventory is never applied, not even partially.
  if (strncmp(view.inventory_id, s->inventory_id, LS_INV_ID_CHARS) != 0) return LS_ERR_FOREIGN;
  if (view.type == LS_ENTRY_FIELDS) {
    st = applyFieldsEntry(s, view);
  } else if (view.type == LS_ENTRY_NEW_SPOOL || view.type == LS_ENTRY_NEW_FILAMENT ||
             view.type == LS_ENTRY_NEW_VENDOR || view.type == LS_ENTRY_NEW_FIELD_DEF) {
    const uint8_t target = view.type == LS_ENTRY_NEW_SPOOL ? LS_TYPE_SPOOL
                         : view.type == LS_ENTRY_NEW_FILAMENT ? LS_TYPE_FILAMENT
                         : view.type == LS_ENTRY_NEW_VENDOR ? LS_TYPE_VENDOR : LS_TYPE_FIELD_DEF;
    st = addNewRecord(s, view, target);
  } else if (view.type == LS_ENTRY_DELETE) {
    if (view.payload_len < 5) return LS_ERR_CORRUPT;
    st = lsStoreDeleteRecord(s, view.payload[0], lsGetU32(view.payload + 1), view.seq);
  } else if (view.type == LS_ENTRY_ACK) {
    if (view.payload_len < 5) return LS_ERR_CORRUPT;
    const uint8_t slot = view.payload[0];
    if (slot >= LS_CONSUMER_SLOTS) return LS_ERR_BAD_ARG;
    s->consumers[slot].ack_seq = lsGetU32(view.payload + 1);
    st = LS_OK;
  } else if (view.type == LS_ENTRY_ARCHIVE) {
    st = applyArchiveEntry(s, view);
  } else if (view.type == LS_ENTRY_RESTORE) {
    st = applyRestoreEntry(s, view);
  } else if (view.type == LS_ENTRY_DELETE_KEY) {
    st = applyDeleteKeyEntry(s, view);
  } else if (view.type == LS_ENTRY_NEW_SPOOL_FIELDS) {
    st = applyNewSpoolFieldsEntry(s, view);
  } else {
    st = LS_ERR_BAD_ARG;
  }
  if (st == LS_OK && view.seq > s->seq) s->seq = view.seq;
  return st;
}

// ------------------------------------------------------------
//  Archive index and archive record (N-13)
// ------------------------------------------------------------

static void indexEntryFromSpool(const LsSpoolRec& spool, LsArchiveIndexEntry* e) {
  memset(e, 0, sizeof(*e));
  e->spool_id = spool.id;
  e->rev_seq = spool.rev_seq;
  memcpy(e->ss_key, spool.ss_key, LS_KEY_CHARS);
  const uint8_t n = spool.tag_count > LS_MAX_TAGS_PER_SPOOL ? (uint8_t)LS_MAX_TAGS_PER_SPOOL : spool.tag_count;
  e->tag_count = n;
  for (uint8_t i = 0; i < n; i++) {
    uint8_t packed[LS_UID_PACK_BYTES];
    const uint8_t len = lsUidPack(spool.tags[i].uid, packed);
    e->tag_len[i] = len;
    if (len) memcpy(e->tags[i], packed, len);
  }
  lsArchiveIndexSeal(e);
}

void lsArchiveIndexSeal(LsArchiveIndexEntry* e) {
  if (!e) return;
  memset(e->reserved, 0, sizeof(e->reserved));
  e->reserved[4] = 0xA5;
  lsPutU32(e->reserved, lsCrc32(e, offsetof(LsArchiveIndexEntry, reserved)));
}

bool lsArchiveIndexEntryValid(const LsArchiveIndexEntry* e) {
  if (!e) return false;
  // Entries written before the reserved bytes carried a seal stay valid.
  if (e->reserved[4] != 0xA5) return true;
  return lsGetU32(e->reserved) == lsCrc32(e, offsetof(LsArchiveIndexEntry, reserved));
}

void lsArchiveInit(LsArchiveIndex* a) {
  if (a) memset(a, 0, sizeof(*a));
}

bool lsArchiveKeyTaken(const LsArchiveIndex* a, const char* key) {
  if (!a || !key) return false;
  for (uint32_t i = 0; i < a->count; i++) {
    if (strncmp(a->entries[i].ss_key, key, LS_KEY_CHARS) == 0) return true;
  }
  return false;
}

int lsArchiveFindByNumber(const LsArchiveIndex* a, uint32_t id) {
  if (!a) return -1;
  for (uint32_t i = 0; i < a->count; i++) {
    if (a->entries[i].spool_id == id) return (int)i;
  }
  return -1;
}

int lsArchiveFindByTag(const LsArchiveIndex* a, const char* uid) {
  if (!a) return -1;
  uint8_t q[LS_UID_PACK_BYTES];
  const uint8_t qlen = lsUidPack(uid, q);
  if (qlen == 0) return -1;
  for (uint32_t i = 0; i < a->count; i++) {
    const LsArchiveIndexEntry* e = &a->entries[i];
    const uint8_t n = e->tag_count > LS_MAX_TAGS_PER_SPOOL ? (uint8_t)LS_MAX_TAGS_PER_SPOOL : e->tag_count;
    for (uint8_t k = 0; k < n; k++) {
      if (e->tag_len[k] == qlen && memcmp(e->tags[k], q, qlen) == 0) return (int)i;
    }
  }
  return -1;
}

LsStatus lsArchiveIndexAdd(LsArchiveIndex* a, const LsSpoolRec& spool) {
  if (!a || !lsKeyValid(spool.ss_key)) return LS_ERR_BAD_ARG;
  if (a->count >= LS_MAX_ARCHIVE_SPOOLS) return LS_ERR_ARCHIVE_FULL;  // LS-18
  if (lsArchiveFindByNumber(a, spool.id) >= 0) return LS_ERR_DUPLICATE;
  if (lsArchiveKeyTaken(a, spool.ss_key)) return LS_ERR_DUPLICATE;
  indexEntryFromSpool(spool, &a->entries[a->count]);
  a->count++;
  return LS_OK;
}

bool lsArchiveIndexRemove(LsArchiveIndex* a, uint32_t spool_id) {
  if (!a) return false;
  const int idx = lsArchiveFindByNumber(a, spool_id);
  if (idx < 0) return false;
  for (uint32_t i = (uint32_t)idx; i + 1 < a->count; i++) a->entries[i] = a->entries[i + 1];
  a->count--;
  return true;
}

size_t lsArchiveRecordEncode(const LsSpoolRec& spool, const LsFilamentRec& fil,
                             const LsVendorRec& ven, uint8_t* out, size_t out_size) {
  if (!out || out_size < LS_ARCHIVE_RECORD_BYTES) return 0;
  memset(out, 0, LS_ARCHIVE_RECORD_BYTES);
  if (lsSpoolEncode(spool, out, LS_SPOOL_RECORD_BYTES) != LS_OK) return 0;
  if (lsFilamentEncode(fil, out + LS_SPOOL_RECORD_BYTES, LS_FILAMENT_RECORD_BYTES) != LS_OK) return 0;
  if (lsVendorEncode(ven, out + LS_SPOOL_RECORD_BYTES + LS_FILAMENT_RECORD_BYTES,
                     LS_VENDOR_RECORD_BYTES) != LS_OK) return 0;
  return LS_ARCHIVE_RECORD_BYTES;
}

LsStatus lsArchiveRecordDecode(const uint8_t* in, size_t in_size, LsSpoolRec& spool,
                               LsFilamentRec& fil, LsVendorRec& ven) {
  if (!in || in_size < LS_ARCHIVE_RECORD_BYTES) return LS_ERR_BAD_ARG;
  LsStatus st = lsSpoolDecode(in, LS_SPOOL_RECORD_BYTES, spool);
  if (st != LS_OK) return st;
  st = lsFilamentDecode(in + LS_SPOOL_RECORD_BYTES, LS_FILAMENT_RECORD_BYTES, fil);
  if (st != LS_OK) return st;
  return lsVendorDecode(in + LS_SPOOL_RECORD_BYTES + LS_FILAMENT_RECORD_BYTES,
                        LS_VENDOR_RECORD_BYTES, ven);
}

LsStatus lsArchiveRecordReadIndex(const uint8_t* in, size_t in_size, LsArchiveIndexEntry& out) {
  if (!in || in_size < LS_ARCHIVE_RECORD_BYTES) return LS_ERR_BAD_ARG;
  LsSpoolRec sp;
  const LsStatus st = lsSpoolDecode(in, LS_SPOOL_RECORD_BYTES, sp);
  if (st != LS_OK) return st;
  indexEntryFromSpool(sp, &out);
  return LS_OK;
}

// ------------------------------------------------------------
//  Flash ring buffer (N-03)
// ------------------------------------------------------------

struct LsSectorInfo {
  bool header_ok;
  uint32_t header_seq;
  uint32_t entry_count;
  uint32_t end_off;
  bool unreleased;
};

static const uint8_t* sectorPtr(const LsFlashBuffer* b, uint32_t idx) {
  return b->mem + (size_t)idx * LS_FLASH_SECTOR_BYTES;
}

static void sectorScan(const uint8_t* sec, uint32_t released_seq, LsSectorInfo* info) {
  memset(info, 0, sizeof(*info));
  info->header_ok = lsGetU32(sec) == LS_SECTOR_MAGIC && sec[LS_SEC_OFF_VERSION] == LS_FORMAT_VERSION &&
                    lsGetU32(sec + LS_SEC_OFF_CRC) == lsCrc32(sec, LS_SEC_OFF_CRC);
  info->header_seq = lsGetU32(sec + LS_SEC_OFF_SEQ);
  uint32_t pos = LS_FLASH_SECTOR_HEADER_BYTES;
  while (pos + LS_ENTRY_OVERHEAD <= LS_FLASH_SECTOR_BYTES) {
    LsEntryView v;
    size_t consumed = 0;
    if (lsEntryDecode(sec + pos, LS_FLASH_SECTOR_BYTES - pos, v, &consumed) != LS_OK) break;
    info->entry_count++;
    if (v.seq > released_seq) info->unreleased = true;
    pos += (uint32_t)consumed;
  }
  info->end_off = pos;
}

static void sectorWriteHeader(uint8_t* sec, uint32_t seq) {
  memset(sec, 0xFF, LS_FLASH_SECTOR_BYTES);
  lsPutU32(sec + LS_SEC_OFF_MAGIC, LS_SECTOR_MAGIC);
  sec[LS_SEC_OFF_VERSION] = LS_FORMAT_VERSION;
  sec[LS_SEC_OFF_VERSION + 1] = 0;
  sec[LS_SEC_OFF_VERSION + 2] = 0;
  sec[LS_SEC_OFF_VERSION + 3] = 0;
  lsPutU32(sec + LS_SEC_OFF_SEQ, seq);
  lsPutU32(sec + LS_SEC_OFF_CRC, lsCrc32(sec, LS_SEC_OFF_CRC));
}

void lsFlashEraseAll(LsFlashBuffer* b, uint8_t* mem) {
  if (!b) return;
  memset(b, 0, sizeof(*b));
  b->mem = mem;
  if (!mem) return;
  memset(mem, 0xFF, LS_FLASH_BUFFER_BYTES);
  b->write_sector = 0;
  b->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
  b->next_sector_seq = 1;
  b->released_seq = 0;
  b->started = 0;
}

LsStatus lsFlashResume(LsFlashBuffer* b, uint8_t* mem) {
  if (!b || !mem) return LS_ERR_BAD_ARG;
  memset(b, 0, sizeof(*b));
  b->mem = mem;
  int best = -1;
  uint32_t best_seq = 0;
  for (uint32_t i = 0; i < LS_FLASH_SECTORS; i++) {
    LsSectorInfo info;
    sectorScan(sectorPtr(b, i), 0, &info);
    if (!info.header_ok) continue;
    if (best < 0 || info.header_seq > best_seq) {
      best = (int)i;
      best_seq = info.header_seq;
    }
  }
  if (best < 0) {
    // No valid sector header: start clean at sector 0.
    sectorWriteHeader(mem, 1);
    b->write_sector = 0;
    b->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
    b->next_sector_seq = 2;
    b->released_seq = 0;
    b->started = 1;
    return LS_OK;
  }
  LsSectorInfo info;
  sectorScan(sectorPtr(b, (uint32_t)best), 0, &info);
  b->write_sector = (uint32_t)best;
  b->write_off = info.end_off;
  b->next_sector_seq = best_seq + 1;
  b->released_seq = 0;
  b->started = 1;
  return LS_OK;
}

LsStatus lsFlashAppend(LsFlashBuffer* b, const uint8_t* entry, size_t len) {
  if (!b || !b->mem || !entry) return LS_ERR_BAD_ARG;
  if (len < LS_ENTRY_OVERHEAD || len > LS_FLASH_SECTOR_BYTES - LS_FLASH_SECTOR_HEADER_BYTES)
    return LS_ERR_FULL;
  if (!b->started) {
    sectorWriteHeader(b->mem + (size_t)b->write_sector * LS_FLASH_SECTOR_BYTES, b->next_sector_seq++);
    b->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
    b->started = 1;
  }
  if ((size_t)b->write_off + len > LS_FLASH_SECTOR_BYTES) {
    const uint32_t next = (b->write_sector + 1u) % LS_FLASH_SECTORS;
    LsSectorInfo info;
    sectorScan(sectorPtr(b, next), b->released_seq, &info);
    if (info.unreleased) return LS_ERR_FULL;  // LS-05: next sector holds unreleased entries
    sectorWriteHeader(b->mem + (size_t)next * LS_FLASH_SECTOR_BYTES, b->next_sector_seq++);
    b->write_sector = next;
    b->write_off = LS_FLASH_SECTOR_HEADER_BYTES;
  }
  memcpy(b->mem + (size_t)b->write_sector * LS_FLASH_SECTOR_BYTES + b->write_off, entry, len);
  b->write_off += (uint32_t)len;
  return LS_OK;
}

LsStatus lsFlashRelease(LsFlashBuffer* b, uint32_t upto_seq) {
  if (!b) return LS_ERR_BAD_ARG;
  if (upto_seq > b->released_seq) b->released_seq = upto_seq;
  return LS_OK;
}

uint32_t lsFlashCollect(const LsFlashBuffer* b, LsFlashEntryRef* out, uint32_t max) {
  if (!b || !b->mem) return 0;
  uint32_t written = 0;
  bool have_last = false;
  uint32_t last_seq = 0;
  for (;;) {
    int best = -1;
    uint32_t best_seq = 0;
    for (uint32_t i = 0; i < LS_FLASH_SECTORS; i++) {
      const uint8_t* sec = sectorPtr(b, i);
      if (lsGetU32(sec) != LS_SECTOR_MAGIC || sec[LS_SEC_OFF_VERSION] != LS_FORMAT_VERSION ||
          lsGetU32(sec + LS_SEC_OFF_CRC) != lsCrc32(sec, LS_SEC_OFF_CRC)) continue;
      const uint32_t seq = lsGetU32(sec + LS_SEC_OFF_SEQ);
      if (have_last && seq <= last_seq) continue;
      if (best < 0 || seq < best_seq) {
        best = (int)i;
        best_seq = seq;
      }
    }
    if (best < 0) break;
    const uint8_t* sec = sectorPtr(b, (uint32_t)best);
    uint32_t pos = LS_FLASH_SECTOR_HEADER_BYTES;
    while (pos + LS_ENTRY_OVERHEAD <= LS_FLASH_SECTOR_BYTES) {
      LsEntryView v;
      size_t consumed = 0;
      if (lsEntryDecode(sec + pos, LS_FLASH_SECTOR_BYTES - pos, v, &consumed) != LS_OK) break;
      if (written < max) {
        out[written].data = sec + pos;
        out[written].len = (uint32_t)consumed;
        written++;
      }
      pos += (uint32_t)consumed;
    }
    have_last = true;
    last_seq = best_seq;
  }
  return written;
}
