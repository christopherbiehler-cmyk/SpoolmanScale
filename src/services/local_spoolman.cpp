#include "services/local_spoolman.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "services/local_spoolman_json.h"
#include "services/local_spoolman_query.h"

// ------------------------------------------------------------
//  Query / body helpers
// ------------------------------------------------------------

// Returns a pointer to a NUL-terminated copy of the value of key in a
// query string ("a=b&c=d"), or null. No percent decoding (UIDs are hex).
static const char* qsGet(const char* query, const char* key) {
  static char val[80];
  if (!query || !key) return nullptr;
  const size_t klen = strlen(key);
  const char* p = query;
  while (*p) {
    if (strncmp(p, key, klen) == 0 && p[klen] == '=') {
      const char* v = p + klen + 1;
      size_t i = 0;
      while (v[i] && v[i] != '&' && i + 1 < sizeof(val)) { val[i] = v[i]; i++; }
      val[i] = '\0';
      return val;
    }
    const char* amp = strchr(p, '&');
    if (!amp) break;
    p = amp + 1;
  }
  return nullptr;
}

// Reads a JSON number at the first top-level key (loose, no nested search).
static float bodyNum(const uint8_t* body, size_t len, const char* key, bool* present) {
  *present = false;
  char pat[48];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char* s = (const char*)body;
  const char* end = s + len;
  const char* k = strstr(s, pat);
  if (!k) return 0.0f;
  const char* colon = strchr(k + strlen(pat), ':');
  if (!colon || colon >= end) return 0.0f;
  *present = true;
  return (float)atof(colon + 1);
}

// Skips blanks after the colon of the value that follows key.
static const char* bodyValue(const uint8_t* body, size_t len, const char* key, const char** end_out) {
  char pat[48];
  snprintf(pat, sizeof(pat), "\"%s\"", key);
  const char* s = (const char*)body;
  const char* end = s + len;
  const char* k = strstr(s, pat);
  if (!k) return nullptr;
  const char* colon = strchr(k + strlen(pat), ':');
  if (!colon || colon >= end) return nullptr;
  const char* v = colon + 1;
  while (v < end && (*v == ' ' || *v == '\t' || *v == '\r' || *v == '\n')) v++;
  if (end_out) *end_out = end;
  return v < end ? v : nullptr;
}

static bool bodyStr(const uint8_t* body, size_t len, const char* key, char* out, size_t out_size) {
  out[0] = '\0';
  const char* end = nullptr;
  const char* v = bodyValue(body, len, key, &end);
  // Only a JSON string value counts; null, a number or true/false is not one.
  if (!v || *v != '"') return false;
  const char* q2 = (const char*)memchr(v + 1, '"', (size_t)(end - (v + 1)));
  if (!q2) return false;
  size_t n = (size_t)(q2 - (v + 1));
  if (n >= out_size) n = out_size - 1;
  memcpy(out, v + 1, n);
  out[n] = '\0';
  return true;
}

static bool bodyBool(const uint8_t* body, size_t len, const char* key, bool* out) {
  const char* end = nullptr;
  const char* v = bodyValue(body, len, key, &end);
  if (!v) return false;
  if ((size_t)(end - v) >= 4 && strncmp(v, "true", 4) == 0) { *out = true; return true; }
  if ((size_t)(end - v) >= 5 && strncmp(v, "false", 5) == 0) { *out = false; return true; }
  return false;
}

// True when the value of key is the JSON literal null (an explicit clear).
static bool bodyNull(const uint8_t* body, size_t len, const char* key) {
  const char* end = nullptr;
  const char* v = bodyValue(body, len, key, &end);
  return v && (size_t)(end - v) >= 4 && strncmp(v, "null", 4) == 0;
}

static bool bodyRevSeq(const uint8_t* body, size_t len, uint32_t* out) {
  bool present = false;
  const float v = bodyNum(body, len, "rev_seq", &present);
  if (!present) return false;
  *out = (uint32_t)v;
  return true;
}

// Whether the query asks for archived spools.
// Percent-decodes a query value ("%22X%20Y%22" -> "\"X Y\"").
static void urlDecode(const char* in, char* out, size_t n) {
  size_t o = 0;
  for (const char* p = in; *p && o + 1 < n; p++) {
    if (*p == '%' && p[1] && p[2]) {
      const char hi = p[1], lo = p[2];
      const int a = (hi >= '0' && hi <= '9') ? hi - '0' : (hi >= 'A' && hi <= 'F') ? hi - 'A' + 10 : (hi >= 'a' && hi <= 'f') ? hi - 'a' + 10 : -1;
      const int b = (lo >= '0' && lo <= '9') ? lo - '0' : (lo >= 'A' && lo <= 'F') ? lo - 'A' + 10 : (lo >= 'a' && lo <= 'f') ? lo - 'a' + 10 : -1;
      if (a >= 0 && b >= 0) { out[o++] = (char)((a << 4) | b); p += 2; continue; }
    }
    out[o++] = (*p == '+') ? ' ' : *p;
  }
  out[o] = '\0';
}

// An exact-match query value: decoded and with Spoolman's surrounding quotes
// removed ("name=%22Bambu%20Lab%22"). False when the key is not in the query.
bool lsQueryExact(const char* query, const char* key, char* out, size_t n) {
  const char* raw = qsGet(query, key);
  if (!raw) return false;
  char dec[192];
  urlDecode(raw, dec, sizeof(dec));
  size_t len = strlen(dec);
  if (len >= 2 && dec[0] == '"' && dec[len - 1] == '"') {
    memmove(dec, dec + 1, len - 2);
    dec[len - 2] = '\0';
  }
  snprintf(out, n, "%s", dec);
  return true;
}

// A plain (unquoted) query value, percent-decoded. False when the key is absent.
static bool qPlain(const char* query, const char* key, char* out, size_t n) {
  const char* raw = qsGet(query, key);
  if (!raw) { if (out && n) out[0] = '\0'; return false; }
  char dec[160];
  urlDecode(raw, dec, sizeof(dec));
  snprintf(out, n, "%s", dec);
  return true;
}

static int err(Jw* w, int status, const char* code, const char* msg);

static int commitCode(const LsSpoolmanCtx& ctx, Jw& w, const uint8_t* ent, size_t elen, bool required) {
  if (!elen) return err(&w, 500, "LS-14", "encode");
  if (!ctx.commit) return required ? err(&w, 501, "", "read only") : 0;
  const int st = ctx.commit(ctx.commit_ctx, ent, elen);
  if (st == LS_OK) return 0;
  if (st == LS_ERR_FULL) return err(&w, 503, "LS-05", "buffer full");
  if (st == LS_ERR_LIMIT) return err(&w, 422, "LS-09", "limit reached");
  return err(&w, 500, "LS-14", "commit failed");
}

// DELETE /api/v1/{spool|filament|vendor}/{id}: removes the record and leaves a
// deletion mark through the journal (commit).
static int deleteTarget(const LsSpoolmanCtx& ctx, uint8_t target, uint32_t id, Jw& w) {
  int exists = -1;
  if (target == LS_TYPE_SPOOL) exists = lsStoreFindSpoolById(ctx.store, id);
  else if (target == LS_TYPE_FILAMENT) exists = lsStoreFindFilamentById(ctx.store, id);
  else exists = lsStoreFindVendorById(ctx.store, id);
  if (exists < 0) return err(&w, 404, "", "not found");
  if (!ctx.commit) return err(&w, 501, "", "read only");
  uint8_t pay[8];
  lsPayloadDelete(target, id, pay);
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  LsEntryView ev = {};
  ev.type = LS_ENTRY_DELETE;
  ev.seq = seq;
  snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
  ev.payload = pay;
  ev.payload_len = 5;
  uint8_t ent[LS_ENTRY_OVERHEAD + 8];
  const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
  const int cc = commitCode(ctx, w, ent, elen, true);
  if (cc) return cc;
  jwRaw(&w, "{}");
  return 200;
}

bool lsQueryAllowArchived(const char* query) {
  const char* v = qsGet(query, "allow_archived");
  return v && strcmp(v, "true") == 0;
}

// ------------------------------------------------------------
//  Lookups
// ------------------------------------------------------------

static int spoolSlotFor(const LsStore* s, uint32_t id) { return lsStoreFindSpoolById(s, id); }

static bool hasFreeSpoolSlot(const LsStore* s) {
  LsSpoolRec tmp;
  for (int i = 0; i < (int)LS_MAX_ACTIVE_SPOOLS; i++)
    if (lsStoreGetSpool(s, i, tmp) != LS_OK) return true;
  return false;
}

void lsLookupFilamentVendor(const LsStore* s, uint32_t filament_id, LsFilamentRec* f, LsVendorRec* v) {
  f->id = 0;
  v->id = 0;
  const int fs = lsStoreFindFilamentById(s, filament_id);
  if (fs < 0) return;
  (void)lsStoreGetFilament(s, fs, *f);
  const int vs = lsStoreFindVendorById(s, f->vendor_id);
  if (vs >= 0) (void)lsStoreGetVendor(s, vs, *v);
}

// ------------------------------------------------------------
//  Errors
// ------------------------------------------------------------

static char s_last_code[6] = "";

void lsSpoolmanLastError(const LsSpoolmanCtx& ctx, char code[6]) {
  (void)ctx;
  if (!code) return;
  memcpy(code, s_last_code, 5);
  code[5] = '\0';
}

static void setErr(const char* code) {
  if (code) snprintf(s_last_code, sizeof(s_last_code), "%s", code);
  else s_last_code[0] = '\0';
}

static int err(Jw* w, int status, const char* code, const char* msg) {
  setErr(code);
  jwRaw(w, "{\"message\":");
  jwStr(w, msg ? msg : "");
  jwRaw(w, ",\"code\":");
  jwStr(w, code ? code : "");
  jwRaw(w, "}");
  return status;
}

// ------------------------------------------------------------
//  Spool list (filters, sort, limit)
// ------------------------------------------------------------

bool lsSpoolHasTag(const LsSpoolRec& s, const char* uid) {
  uint8_t q[LS_UID_PACK_BYTES];
  const uint8_t qlen = lsUidPack(uid, q);
  if (!qlen) return false;
  for (uint8_t t = 0; t < s.tag_count && t < LS_MAX_TAGS_PER_SPOOL; t++) {
    uint8_t a[LS_UID_PACK_BYTES];
    const uint8_t la = lsUidPack(s.tags[t].uid, a);
    if (la && la == qlen && memcmp(a, q, la) == 0) return true;
  }
  return false;
}

static void emitSpoolListed(const LsSpoolmanCtx& ctx, Jw& w, const LsSpoolRec& s, bool& first) {
  LsFilamentRec f;
  LsVendorRec v;
  lsLookupFilamentVendor(ctx.store, s.filament_id, &f, &v);
  if (!first) jwCh(&w, ',');
  first = false;
  jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url);
}

// Copies a query value into a local buffer (qsGet() uses one shared buffer,
// so a second call overwrites the first).
bool lsQueryCopy(const char* query, const char* key, char* out, size_t n) {
  const char* v = qsGet(query, key);
  if (!v) return false;
  snprintf(out, n, "%s", v);
  return true;
}

static int spoolList(const LsSpoolmanCtx& ctx, const char* query, Jw& w) {
  const bool arch = lsQueryAllowArchived(query);
  char tag[80] = "";
  const bool hasTag = lsQueryCopy(query, "tag", tag, sizeof(tag));
  char wantKey[LS_KEY_CHARS + 8] = "";
  const bool hasKey = lsQueryExact(query, "extra.ss_key", wantKey, sizeof(wantKey));
  char sort[16] = "";
  (void)lsQueryCopy(query, "sort", sort, sizeof(sort));
  char lim[16] = "";
  const int limit = lsQueryCopy(query, "limit", lim, sizeof(lim)) ? atoi(lim) : 0;
  const bool desc = strcmp(sort, "id:desc") == 0;
  jwCh(&w, '[');
  bool first = true;
  int emitted = 0;
  uint32_t lastId = 0xFFFFFFFFu;
  for (;;) {
    int bestSlot = -1;
    uint32_t bestId = 0;
    for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
      LsSpoolRec s;
      if (lsStoreGetSpool(ctx.store, (int)i, s) != LS_OK) continue;
      if (!arch && s.archived) continue;
      if (hasTag && !lsSpoolHasTag(s, tag)) continue;
      if (hasKey && strncmp(s.ss_key, wantKey, LS_KEY_CHARS) != 0) continue;
      if (!desc) {
        if (limit > 0 && emitted >= limit) break;
        emitSpoolListed(ctx, w, s, first);
        emitted++;
      } else if (s.id < lastId && (bestSlot < 0 || s.id > bestId)) {
        bestSlot = (int)i;
        bestId = s.id;
      }
    }
    if (!desc || bestSlot < 0) break;
    LsSpoolRec best;
    if (lsStoreGetSpool(ctx.store, bestSlot, best) != LS_OK) break;
    emitSpoolListed(ctx, w, best, first);
    emitted++;
    lastId = bestId;
    if (limit > 0 && emitted >= limit) break;
  }
  jwCh(&w, ']');
  return 200;
}

// ------------------------------------------------------------
//  Handle
// ------------------------------------------------------------

int lsSpoolmanHandle(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, char* out, size_t out_size) {
  Jw w;
  jwInit(&w, out, out_size);
  const char* method = req.method;
  const char* path = req.path;
  const char* query = req.query;
  const uint8_t* body = req.body;
  const size_t body_len = req.body_len;
  if (!ctx.store || !method || !path || !out || out_size == 0) return err(&w, 500, "LS-14", "store missing");
  const bool get = strcmp(method, "GET") == 0;
  const bool post = strcmp(method, "POST") == 0;
  const bool patch = strcmp(method, "PATCH") == 0;
  const bool put = strcmp(method, "PUT") == 0;
  const bool del = strcmp(method, "DELETE") == 0;
  (void)del;

  // --- health / info ---
  if (!strcmp(path, "/api/v1/health")) {
    jwRaw(&w, "{}");
    return 200;
  }
  if (!strcmp(path, "/api/v1/info")) {
    jwRaw(&w, "{\"version\":\"0.27.0\",\"server\":{\"name\":\"SpoolmanScale\",\"version\":\"0.27.0\"}}");
    return 200;
  }
  if (!strcmp(path, "/api/v1/setting/base_url")) {
    if (!get) return err(&w, 501, "", "not built");
    char raw[200];
    snprintf(raw, sizeof(raw), "\"%s\"", ctx.base_url ? ctx.base_url : "");
    jwCh(&w, '{');
    jwStr(&w, "value"); jwCh(&w, ':'); jwStr(&w, raw);
    jwCh(&w, '}');
    return 200;
  }

  // --- field definitions ---
  if (!strncmp(path, "/api/v1/field/", 14)) {
    const char* rest = path + 14;
    if (get) {
      // GET /api/v1/field/{target}
      uint8_t target = LS_TYPE_NONE;
      if (!strcmp(rest, "spool")) target = LS_TYPE_SPOOL;
      else if (!strcmp(rest, "filament")) target = LS_TYPE_FILAMENT;
      else if (!strcmp(rest, "vendor")) target = LS_TYPE_VENDOR;
      else return err(&w, 404, "", "unknown field target");
      jwCh(&w, '[');
      bool first = true;
      for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
        LsFieldDef fd;
        if (lsStoreGetFieldDef(ctx.store, (int)i, fd) != LS_OK) continue;
        if (fd.target != target) continue;
        if (!first) jwCh(&w, ',');
        first = false;
        jwCh(&w, '{');
        jwStr(&w, "key"); jwCh(&w, ':'); jwStr(&w, fd.key); jwCh(&w, ',');
        jwStr(&w, "name"); jwCh(&w, ':'); jwStr(&w, fd.name); jwCh(&w, ',');
        jwStr(&w, "field_type"); jwCh(&w, ':');
        jwStr(&w, fd.field_type == LS_FT_INT ? "int" : fd.field_type == LS_FT_FLOAT ? "float" :
                    fd.field_type == LS_FT_BOOL ? "bool" : "text");
        jwCh(&w, ',');
        jwStr(&w, "default_value"); jwCh(&w, ':'); jwStr(&w, fd.default_value);
        jwCh(&w, '}');
      }
      jwCh(&w, ']');
      return 200;
    }
    if (post) {
      // POST /api/v1/field/{target}/{key}
      const char* slash = strchr(rest, '/');
      if (!slash) return err(&w, 404, "", "unknown field");
      char target[16];
      const size_t tn = (size_t)(slash - rest);
      if (tn >= sizeof(target)) return err(&w, 404, "", "unknown field");
      memcpy(target, rest, tn);
      target[tn] = '\0';
      const char* key = slash + 1;
      uint8_t tgt = LS_TYPE_NONE;
      if (!strcmp(target, "spool")) tgt = LS_TYPE_SPOOL;
      else if (!strcmp(target, "filament")) tgt = LS_TYPE_FILAMENT;
      else if (!strcmp(target, "vendor")) tgt = LS_TYPE_VENDOR;
      else return err(&w, 404, "", "unknown field target");
      LsFieldDef fd = {};
      fd.target = tgt;
      fd.field_type = LS_FT_TEXT;
      fd.rev_seq = ctx.store->seq;
      fd.updated_at = ctx.store->seq ? ctx.store->seq : 0;
      if (!key[0] || strlen(key) >= LS_FIELDDEF_KEY_MAX) return err(&w, 422, "", "bad field key");
      snprintf(fd.key, sizeof(fd.key), "%s", key);
      char name[LS_FIELDDEF_NAME_MAX];
      if (!bodyStr(body, body_len, "name", name, sizeof(name))) snprintf(name, sizeof(name), "%s", key);
      snprintf(fd.name, sizeof(fd.name), "%s", name);
      char defv[LS_FIELDDEF_DEFAULT_MAX];
      if (bodyStr(body, body_len, "default_value", defv, sizeof(defv))) snprintf(fd.default_value, sizeof(fd.default_value), "%s", defv);
      else snprintf(fd.default_value, sizeof(fd.default_value), "\"\"");
      // field id: number of existing field defs + 1
      uint32_t nid = 0;
      for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
        LsFieldDef t;
        if (lsStoreGetFieldDef(ctx.store, (int)i, t) == LS_OK && t.id >= nid) nid = t.id + 1;
      }
      fd.id = nid ? nid : 1;
      uint8_t rec[LS_FIELD_DEF_RECORD_BYTES];
      if (lsFieldDefEncode(fd, rec, sizeof(rec)) != LS_OK) return err(&w, 500, "LS-14", "encode");
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      LsEntryView ev = {};
      ev.type = LS_ENTRY_NEW_FIELD_DEF;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = rec;
      ev.payload_len = sizeof(rec);
      uint8_t ent[LS_ENTRY_OVERHEAD + LS_FIELD_DEF_RECORD_BYTES];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, false);
        if (cc) return cc;
      jwCh(&w, '{');
      jwStr(&w, "key"); jwCh(&w, ':'); jwStr(&w, fd.key);
      jwCh(&w, '}');
      return 200;
    }
    return err(&w, 404, "", "unknown field route");
  }

  // --- location ---
  if (!strcmp(path, "/api/v1/location")) {
    jwCh(&w, '[');
    bool first = true;
    char seen[LS_MAX_ACTIVE_SPOOLS][LS_SPOOL_LOCATION_MAX];
    uint32_t nseen = 0;
    for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
      LsSpoolRec s;
      if (lsStoreGetSpool(ctx.store, (int)i, s) != LS_OK) continue;
      if (!s.location[0]) continue;
      bool dup = false;
      for (uint32_t j = 0; j < nseen; j++) if (!strcmp(seen[j], s.location)) { dup = true; break; }
      if (dup) continue;
      snprintf(seen[nseen++], LS_SPOOL_LOCATION_MAX, "%s", s.location);
      if (!first) jwCh(&w, ',');
      first = false;
      jwStr(&w, s.location);
    }
    jwCh(&w, ']');
    return 200;
  }

  // --- native tags ---
  if (!strcmp(path, "/api/v1/tag/reader")) {
    jwRaw(&w, "[]");
    return 200;
  }
  if (!strcmp(path, "/api/v1/tag/scan")) {
    if (!post) return err(&w, 405, "", "POST only");
    char uid[LS_TAG_UID_CHARS];
    if (!bodyStr(body, body_len, "uid", uid, sizeof(uid))) return err(&w, 422, "", "uid missing");
    const int slot = lsStoreFindSpoolByTag(ctx.store, uid);
    int aidx = -1;
    if (slot < 0 && ctx.archive_find_tag) aidx = ctx.archive_find_tag(ctx.store, uid);
    jwCh(&w, '{');
    if (slot >= 0 || aidx >= 0) {
      LsSpoolRec s = {}; LsFilamentRec f = {}; LsVendorRec v = {};
      if (slot >= 0) {
        (void)lsStoreGetSpool(ctx.store, slot, s);
        lsLookupFilamentVendor(ctx.store, s.filament_id, &f, &v);
      } else if (ctx.archive_read && !ctx.archive_read(ctx.store, (uint32_t)aidx, &s, &f, &v)) {
        jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwRaw(&w, "null"); jwCh(&w, '}');
        return 200;
      }
      jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwU(&w, s.id); jwCh(&w, ',');
      jwStr(&w, "spool"); jwCh(&w, ':'); jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url);
    } else {
      jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwRaw(&w, "null");
    }
    jwCh(&w, '}');
    return 200;
  }

  // --- vendor ---
  if (!strcmp(path, "/api/v1/vendor")) {
    if (get) {
      char want[LS_VENDOR_NAME_MAX];
      const bool byName = lsQueryExact(query, "name", want, sizeof(want));
      jwCh(&w, '[');
      bool first = true;
      for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
        LsVendorRec v;
        if (lsStoreGetVendor(ctx.store, (int)i, v) != LS_OK) continue;
        if (byName && strcasecmp(v.name, want) != 0) continue;
        if (!first) jwCh(&w, ',');
        first = false;
        jwVendor(&w, v);
      }
      jwCh(&w, ']');
      return 200;
    }
    if (post) {
      char name[LS_VENDOR_NAME_MAX];
      if (!bodyStr(body, body_len, "name", name, sizeof(name)) || !name[0])
        return err(&w, 422, "", "name missing");
      LsVendorRec v = {};
      v.name[0] = '\0';
      snprintf(v.name, sizeof(v.name), "%s", name);
      bool p = false;
      const float ew = bodyNum(body, body_len, "empty_spool_weight", &p);
      if (p && ew > 0) { v.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT; v.empty_spool_weight = ew; }
      uint32_t nid = 0;
      for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
        LsVendorRec t;
        if (lsStoreGetVendor(ctx.store, (int)i, t) == LS_OK && t.id >= nid) nid = t.id + 1;
      }
      v.id = nid ? nid : 1;
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      v.rev_seq = seq;
      v.updated_at = 0;
      // unique key from the seq
      lsKeyMake((uint64_t)seq * 7919u + 13u, v.ss_key);
      uint8_t rec[LS_VENDOR_RECORD_BYTES];
      if (lsVendorEncode(v, rec, sizeof(rec)) != LS_OK) return err(&w, 500, "LS-14", "encode");
      LsEntryView ev = {};
      ev.type = LS_ENTRY_NEW_VENDOR;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = rec;
      ev.payload_len = sizeof(rec);
      uint8_t ent[LS_ENTRY_OVERHEAD + LS_VENDOR_RECORD_BYTES];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, false);
        if (cc) return cc;
      jwVendor(&w, v);
      return 201;
    }
    return err(&w, 405, "", "method");
  }
  if (!strncmp(path, "/api/v1/vendor/", 15)) {
    const uint32_t id = (uint32_t)atol(path + 15);
    const int slot = lsStoreFindVendorById(ctx.store, id);
    if (slot < 0) return err(&w, 404, "", "vendor not found");
    LsVendorRec v;
    (void)lsStoreGetVendor(ctx.store, slot, v);
    if (get) { jwVendor(&w, v); return 200; }
    if (del) return deleteTarget(ctx, LS_TYPE_VENDOR, id, w);
    if (patch) {
      // empty_spool_weight only
      LsVendorRec before = v, after = v;
      bool p = false;
      const float ew = bodyNum(body, body_len, "empty_spool_weight", &p);
      if (p) { after.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT; after.empty_spool_weight = ew; }
      if (!ctx.commit) return err(&w, 501, "", "read only");
      uint8_t pay[64];
      size_t plen = 0;
      if (!lsPatchEncodeVendor(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      LsEntryView ev = {};
      ev.type = LS_ENTRY_FIELDS;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = pay;
      ev.payload_len = (uint16_t)plen;
      uint8_t ent[LS_ENTRY_OVERHEAD + 64];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, true);
      if (cc) return cc;
      jwVendor(&w, after);
      return 200;
    }
    return err(&w, 405, "", "method");
  }

  // --- filament ---
  if (!strcmp(path, "/api/v1/filament")) {
    if (get) {
      char wantExt[LS_FIL_EXTID_MAX], wantArt[LS_FIL_ARTICLE_MAX];
      const bool byExt = lsQueryExact(query, "external_id", wantExt, sizeof(wantExt));
      const bool byArt = lsQueryExact(query, "article_number", wantArt, sizeof(wantArt));
      jwCh(&w, '[');
      bool first = true;
      for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
        LsFilamentRec f;
        LsVendorRec v;
        if (lsStoreGetFilament(ctx.store, (int)i, f) != LS_OK) continue;
        if (byExt && strcmp(f.external_id, wantExt) != 0) continue;
        if (byArt && strcmp(f.article_number, wantArt) != 0) continue;
        const int vs = lsStoreFindVendorById(ctx.store, f.vendor_id);
        if (vs >= 0) (void)lsStoreGetVendor(ctx.store, vs, v);
        if (!first) jwCh(&w, ',');
        first = false;
        jwFilament(&w, f, vs >= 0 ? &v : nullptr);
      }
      jwCh(&w, ']');
      return 200;
    }
    if (post) {
      LsFilamentRec f = {};
      char name[LS_FIL_NAME_MAX], material[LS_FIL_MATERIAL_MAX];
      if (!bodyStr(body, body_len, "name", name, sizeof(name)) || !name[0])
        return err(&w, 422, "", "name missing");
      snprintf(f.name, sizeof(f.name), "%s", name);
      bodyStr(body, body_len, "material", material, sizeof(material));
      snprintf(f.material, sizeof(f.material), "%s", material);
      bool p = false;
      f.vendor_id = (uint32_t)bodyNum(body, body_len, "vendor_id", &p);
      if (!p) { float v2 = bodyNum(body, body_len, "vendor_id", &p); f.vendor_id = (uint32_t)v2; }
      f.density = bodyNum(body, body_len, "density", &p);
      f.diameter = bodyNum(body, body_len, "diameter", &p);
      f.price = bodyNum(body, body_len, "price", &p);
      if (p) f.valid |= LS_FILV_PRICE;
      f.weight = bodyNum(body, body_len, "weight", &p);
      if (p) f.valid |= LS_FILV_WEIGHT;
      f.spool_weight = bodyNum(body, body_len, "spool_weight", &p);
      if (p) f.valid |= LS_FILV_SPOOL_WEIGHT;
      f.extruder_temp = (int16_t)bodyNum(body, body_len, "settings_extruder_temp", &p);
      if (p) f.valid |= LS_FILV_EXTRUDER_TEMP;
      f.bed_temp = (int16_t)bodyNum(body, body_len, "settings_bed_temp", &p);
      if (p) f.valid |= LS_FILV_BED_TEMP;
      char h[LS_FIL_EXTID_MAX];
      if (bodyStr(body, body_len, "external_id", h, sizeof(h))) snprintf(f.external_id, sizeof(f.external_id), "%s", h);
      if (bodyStr(body, body_len, "article_number", h, sizeof(h))) snprintf(f.article_number, sizeof(f.article_number), "%s", h);
      if (bodyStr(body, body_len, "color_hex", h, sizeof(h))) snprintf(f.color_hex, sizeof(f.color_hex), "%s", h);
      if (bodyStr(body, body_len, "multi_color_hexes", h, sizeof(h))) snprintf(f.multi_color_hexes, sizeof(f.multi_color_hexes), "%s", h);
      if (bodyStr(body, body_len, "multi_color_direction", h, sizeof(h))) snprintf(f.multi_color_direction, sizeof(f.multi_color_direction), "%s", h);
      lsFilamentApplyDefaults(&f);
      uint32_t nid = 0;
      for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
        LsFilamentRec t;
        if (lsStoreGetFilament(ctx.store, (int)i, t) == LS_OK && t.id >= nid) nid = t.id + 1;
      }
      f.id = nid ? nid : 1;
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      f.rev_seq = seq;
      lsKeyMake((uint64_t)seq * 7919u + 29u, f.ss_key);
      uint8_t rec[LS_FILAMENT_RECORD_BYTES];
      if (lsFilamentEncode(f, rec, sizeof(rec)) != LS_OK) return err(&w, 500, "LS-14", "encode");
      LsEntryView ev = {};
      ev.type = LS_ENTRY_NEW_FILAMENT;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = rec;
      ev.payload_len = sizeof(rec);
      uint8_t ent[LS_ENTRY_OVERHEAD + LS_FILAMENT_RECORD_BYTES];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, false);
        if (cc) return cc;
      LsVendorRec v;
      const int vs = lsStoreFindVendorById(ctx.store, f.vendor_id);
      if (vs >= 0) (void)lsStoreGetVendor(ctx.store, vs, v);
      jwFilament(&w, f, vs >= 0 ? &v : nullptr);
      return 201;
    }
    return err(&w, 405, "", "method");
  }
  if (!strncmp(path, "/api/v1/filament/", 17)) {
    const uint32_t id = (uint32_t)atol(path + 17);
    const int slot = lsStoreFindFilamentById(ctx.store, id);
    if (slot < 0) return err(&w, 404, "", "filament not found");
    LsFilamentRec f;
    LsVendorRec v;
    (void)lsStoreGetFilament(ctx.store, slot, f);
    const int vs = lsStoreFindVendorById(ctx.store, f.vendor_id);
    if (vs >= 0) (void)lsStoreGetVendor(ctx.store, vs, v);
    if (get) { jwFilament(&w, f, vs >= 0 ? &v : nullptr); return 200; }
    if (del) return deleteTarget(ctx, LS_TYPE_FILAMENT, id, w);
    if (patch) {
      // spool_weight (tare on the filament)
      LsFilamentRec before = f, after = f;
      bool p = false;
      const float sw = bodyNum(body, body_len, "spool_weight", &p);
      if (p) { after.valid |= LS_FILV_SPOOL_WEIGHT; after.spool_weight = sw; }
      if (!ctx.commit) return err(&w, 501, "", "read only");
      uint8_t pay[80];
      size_t plen = 0;
      if (!lsPatchEncodeFilament(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      LsEntryView ev = {};
      ev.type = LS_ENTRY_FIELDS;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = pay;
      ev.payload_len = (uint16_t)plen;
      uint8_t ent[LS_ENTRY_OVERHEAD + 80];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, true);
      if (cc) return cc;
      jwFilament(&w, after, vs >= 0 ? &v : nullptr);
      return 200;
    }
    return err(&w, 405, "", "method");
  }

  // --- spool list / search / create ---
  if (!strcmp(path, "/api/v1/spool")) {
    if (get) return spoolList(ctx, query, w);
    if (post) {
      bool p = false;
      const uint32_t filament_id = (uint32_t)bodyNum(body, body_len, "filament_id", &p);
      if (!p || filament_id == 0) return err(&w, 422, "", "filament_id missing");
      if (!hasFreeSpoolSlot(ctx.store)) return err(&w, 422, "LS-09", "400 active spools; archive a spool first");
      LsSpoolRec s = {};
      s.filament_id = filament_id;
      s.valid |= LS_SPV_FILAMENT;
      const float iw = bodyNum(body, body_len, "initial_weight", &p);
      if (p) { s.valid |= LS_SPV_INITIAL; s.initial_weight = iw; }
      const float sw = bodyNum(body, body_len, "spool_weight", &p);
      if (p && sw > 0) { s.valid |= LS_SPV_SPOOL_WEIGHT; s.spool_weight = sw; }
      const float rw = bodyNum(body, body_len, "remaining_weight", &p);
      if (p) { s.valid |= LS_SPV_REMAINING; s.remaining_weight = rw; }
      char loc[LS_SPOOL_LOCATION_MAX];
      if (bodyStr(body, body_len, "location", loc, sizeof(loc))) snprintf(s.location, sizeof(s.location), "%s", loc);
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      s.id = lsStoreNextSpoolNumber(ctx.store);
      s.rev_seq = seq;
      lsKeyMake((uint64_t)seq * 7919u + 43u, s.ss_key);
      // Compact journal entry (N-03): 8-byte key + fields set on creation.
      uint8_t pay[LS_KEY_CHARS + LS_SPOOL_RECORD_BYTES];
      memcpy(pay, s.ss_key, LS_KEY_CHARS);
      LsSpoolRec zero = {};
      size_t plen = 0;
      if (!lsPatchEncodeSpool(zero, s, pay + LS_KEY_CHARS, sizeof(pay) - LS_KEY_CHARS, &plen))
        return err(&w, 500, "LS-14", "encode");
      LsEntryView ev = {};
      ev.type = LS_ENTRY_NEW_SPOOL_FIELDS;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = pay;
      ev.payload_len = (uint16_t)(LS_KEY_CHARS + plen);
      uint8_t ent[LS_ENTRY_OVERHEAD + sizeof(pay)];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, false);
        if (cc) return cc;
      LsFilamentRec f;
      LsVendorRec v;
      lsLookupFilamentVendor(ctx.store, filament_id, &f, &v);
      jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url);
      return 201;
    }
    return err(&w, 405, "", "method");
  }

  // --- spool by id ---
  if (!strncmp(path, "/api/v1/spool/", 14)) {
    const char* rest = path + 14;
    char seg[24];
    size_t si = 0;
    while (rest[si] && rest[si] != '/' && si + 1 < sizeof(seg)) { seg[si] = rest[si]; si++; }
    seg[si] = '\0';
    const uint32_t id = (uint32_t)atol(seg);
    const char* tail = rest + si;
    if (tail[0] == '/' && strcmp(tail + 1, "measure") == 0) {
      if (!put) return err(&w, 405, "", "PUT only");
      const int slot = spoolSlotFor(ctx.store, id);
      if (slot < 0) return err(&w, 404, "", "spool not found");
      bool p = false;
      const float gross = bodyNum(body, body_len, "weight", &p);
      if (!p) return err(&w, 422, "", "weight missing");
      LsSpoolRec s;
      (void)lsStoreGetSpool(ctx.store, slot, s);
      float tare = 0.0f;
      if (s.valid & LS_SPV_SPOOL_WEIGHT) tare = s.spool_weight;
      else {
        LsFilamentRec f;
        const int fs = lsStoreFindFilamentById(ctx.store, s.filament_id);
        if (fs >= 0 && lsStoreGetFilament(ctx.store, fs, f) == LS_OK) {
          if (f.valid & LS_FILV_SPOOL_WEIGHT) tare = f.spool_weight;
          else {
            const int vs = lsStoreFindVendorById(ctx.store, f.vendor_id);
            LsVendorRec v;
            if (vs >= 0 && lsStoreGetVendor(ctx.store, vs, v) == LS_OK && (v.valid & LS_VENV_EMPTY_SPOOL_WEIGHT))
              tare = v.empty_spool_weight;
          }
        }
      }
      LsSpoolRec before = s, after = s;
      after.valid |= LS_SPV_REMAINING | LS_SPV_LAST_USED;
      after.remaining_weight = gross - tare;
      after.last_used = 0;
      if (!ctx.commit) return err(&w, 501, "", "read only");
      uint8_t pay[96];
      size_t plen = 0;
      if (!lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      LsEntryView ev = {};
      ev.type = LS_ENTRY_FIELDS;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = pay;
      ev.payload_len = (uint16_t)plen;
      uint8_t ent[LS_ENTRY_OVERHEAD + 96];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, true);
      if (cc) return cc;
      LsFilamentRec f;
      LsVendorRec v;
      lsLookupFilamentVendor(ctx.store, s.filament_id, &f, &v);
      jwSpool(&w, after, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url);
      return 200;
    }
    if (tail[0] == '/' && strncmp(tail + 1, "tag", 3) == 0) {
      if (strcmp(tail + 1, "tag") == 0) {
        // POST link
        if (!post) return err(&w, 405, "", "POST only");
        const int slot = spoolSlotFor(ctx.store, id);
        if (slot < 0) return err(&w, 404, "", "spool not found");
        char uid[LS_TAG_UID_CHARS];
        if (!bodyStr(body, body_len, "uid", uid, sizeof(uid))) return err(&w, 422, "", "uid missing");
        // conflict: another active spool holds the tag
        const int other = lsStoreFindSpoolByTag(ctx.store, uid);
        if (other >= 0 && other != slot) {
          LsSpoolRec o;
          (void)lsStoreGetSpool(ctx.store, other, o);
          jwCh(&w, '{');
          jwStr(&w, "message"); jwCh(&w, ':');
          char m[96];
          snprintf(m, sizeof(m), "Tag is already linked to spool %u", (unsigned)o.id);
          jwStr(&w, m);
          jwCh(&w, ',');
          jwStr(&w, "spool_id"); jwCh(&w, ':'); jwU(&w, o.id);
          jwCh(&w, '}');
          return 409;
        }
        LsSpoolRec before, after;
        (void)lsStoreGetSpool(ctx.store, slot, before);
        after = before;
        if (after.tag_count >= LS_MAX_TAGS_PER_SPOOL) return err(&w, 422, "", "too many tags");
        snprintf(after.tags[after.tag_count].uid, LS_TAG_UID_CHARS, "%s", uid);
        after.tags[after.tag_count].format = LS_TAGFMT_NTAG;
        after.tag_count++;
        if (!ctx.commit) return err(&w, 501, "", "read only");
        uint8_t pay[160];
        size_t plen = 0;
        if (!lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
        const uint32_t seq = lsStoreNextSeq(ctx.store);
        LsEntryView ev = {};
        ev.type = LS_ENTRY_FIELDS;
        ev.seq = seq;
        snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
        ev.payload = pay;
        ev.payload_len = (uint16_t)plen;
        uint8_t ent[LS_ENTRY_OVERHEAD + 160];
        const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
        const int cc = commitCode(ctx, w, ent, elen, true);
      if (cc) return cc;
        LsFilamentRec f;
        LsVendorRec v;
        lsLookupFilamentVendor(ctx.store, after.filament_id, &f, &v);
        jwSpool(&w, after, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url);
        return 200;
      }
      if (tail[4] == '/' && del) {
        // DELETE /spool/{id}/tag/{uid}
        const int slot = spoolSlotFor(ctx.store, id);
        if (slot < 0) return err(&w, 404, "", "spool not found");
        const char* uid = tail + 5;
        LsSpoolRec before, after;
        (void)lsStoreGetSpool(ctx.store, slot, before);
        after = before;
        bool found = false;
        for (uint8_t t = 0; t < after.tag_count && t < LS_MAX_TAGS_PER_SPOOL; t++) {
          uint8_t a[LS_UID_PACK_BYTES], b[LS_UID_PACK_BYTES];
          const uint8_t la = lsUidPack(after.tags[t].uid, a);
          const uint8_t lb = lsUidPack(uid, b);
          if (la && la == lb && memcmp(a, b, la) == 0) {
            found = true;
            for (uint8_t k = t; k + 1 < after.tag_count; k++) after.tags[k] = after.tags[k + 1];
            after.tag_count--;
            break;
          }
        }
        if (!found) return err(&w, 404, "", "tag not linked");
        if (!ctx.commit) return err(&w, 501, "", "read only");
        uint8_t pay[160];
        size_t plen = 0;
        if (!lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
        const uint32_t seq = lsStoreNextSeq(ctx.store);
        LsEntryView ev = {};
        ev.type = LS_ENTRY_FIELDS;
        ev.seq = seq;
        snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
        ev.payload = pay;
        ev.payload_len = (uint16_t)plen;
        uint8_t ent[LS_ENTRY_OVERHEAD + 160];
        const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
        const int cc = commitCode(ctx, w, ent, elen, true);
      if (cc) return cc;
        jwRaw(&w, "{}");
        return 200;
      }
      return err(&w, 405, "", "method");
    }
    if (tail[0] == '/' && strcmp(tail + 1, "use") == 0) {
      return err(&w, 501, "", "not built");
    }
    // GET/PATCH /spool/{id}
    int slot = spoolSlotFor(ctx.store, id);
    if (slot < 0 && get && ctx.archive_find_id && ctx.archive_read) {
      const int aidx = ctx.archive_find_id(ctx.store, id);
      if (aidx >= 0) {
        LsSpoolRec asp = {}; LsFilamentRec af = {}; LsVendorRec av = {};
        if (ctx.archive_read(ctx.store, (uint32_t)aidx, &asp, &af, &av)) {
          jwSpool(&w, asp, af.id ? &af : nullptr, av.id ? &av : nullptr, ctx.base_url);
          return 200;
        }
      }
    }
    if (slot < 0) return err(&w, 404, "", "spool not found");
    LsSpoolRec s;
    (void)lsStoreGetSpool(ctx.store, slot, s);
    LsFilamentRec f;
    LsVendorRec v;
    lsLookupFilamentVendor(ctx.store, s.filament_id, &f, &v);
    if (get) { jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url); return 200; }
    if (del) return deleteTarget(ctx, LS_TYPE_SPOOL, id, w);
    if (patch) {
      // Conflict protection: a PATCH carrying a stale rev_seq answers 409 LS-19.
      uint32_t rev = 0;
      if (bodyRevSeq(body, body_len, &rev) && rev < s.rev_seq) return err(&w, 409, "LS-19", "spool changed");
      LsSpoolRec before = s, after = s;
      bool p = false;
      const float rw = bodyNum(body, body_len, "remaining_weight", &p);
      if (p) { after.valid |= LS_SPV_REMAINING; after.remaining_weight = rw; }
      const float iw = bodyNum(body, body_len, "initial_weight", &p);
      if (p) { after.valid |= LS_SPV_INITIAL; after.initial_weight = iw; }
      const float sw = bodyNum(body, body_len, "spool_weight", &p);
      if (p) { after.valid |= LS_SPV_SPOOL_WEIGHT; after.spool_weight = sw; }
      bool arch = false;
      if (bodyBool(body, body_len, "archived", &arch)) after.archived = arch ? 1 : 0;
      char loc[LS_SPOOL_LOCATION_MAX];
      if (bodyStr(body, body_len, "location", loc, sizeof(loc))) snprintf(after.location, sizeof(after.location), "%s", loc);
      else if (bodyNull(body, body_len, "location")) after.location[0] = '\0';
      char lot[LS_SPOOL_LOT_MAX];
      if (bodyStr(body, body_len, "lot_nr", lot, sizeof(lot))) snprintf(after.lot_nr, sizeof(after.lot_nr), "%s", lot);
      else if (bodyNull(body, body_len, "lot_nr")) after.lot_nr[0] = '\0';
      // comment not in the record (own file, P2 storage), not handled here.
      if (!ctx.commit) return err(&w, 501, "", "read only");
      uint8_t pay[256];
      size_t plen = 0;
      if (!lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      LsEntryView ev = {};
      ev.type = LS_ENTRY_FIELDS;
      ev.seq = seq;
      snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
      ev.payload = pay;
      ev.payload_len = (uint16_t)plen;
      uint8_t ent[LS_ENTRY_OVERHEAD + 256];
      const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
      const int cc = commitCode(ctx, w, ent, elen, true);
      if (cc) return cc;
      jwSpool(&w, after, f.id ? &f : nullptr, v.id ? &v : nullptr, ctx.base_url);
      return 200;
    }
    return err(&w, 405, "", "method");
  }

  // --- external filament database: the card catalog (light form, P4) ---
  if (!strncmp(path, "/api/v1/external/", 17)) {
    const char* rest = path + 17;
    if (!strcmp(rest, "manufacturer")) {
      const int st = lsCatalogIndexJson(ctx.catalog, out, out_size);
      if (st == 404) return err(&w, 404, "LS-10", "catalog missing");
      if (st == 422) return err(&w, 422, "LS-11", "catalog damaged");
      return st;
    }
    if (!strcmp(rest, "filament")) {
      char maker[72] = "", material[40] = "";
      (void)qPlain(query, "manufacturer", maker, sizeof(maker));
      (void)qPlain(query, "material", material, sizeof(material));
      const int st = lsCatalogListJson(ctx.catalog, maker, material, out, out_size);
      if (st == 404) return err(&w, 404, "LS-10", "catalog missing");
      if (st == 422) return err(&w, 422, "LS-11", "catalog damaged");
      return st;
    }
    return err(&w, 404, "", "not built");
  }

  return err(&w, 404, "", "unknown route");
}
