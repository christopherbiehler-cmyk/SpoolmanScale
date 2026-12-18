#include "services/local_import.h"

#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Streaming import for backups that are too large to hold as one JSON
// document in the 2 MB PSRAM of the board (400 active + 2 000 archived
// spools). The input is read twice from a seekable source (the SD temp file):
// pass 1 builds the new active store and validates the archive ids/keys, pass 2
// writes the archive records and commits its index. Each array element is
// parsed on its own with the same small filter the in-memory import uses.

struct StreamAlloc : ArduinoJson::Allocator {
  void* allocate(size_t size) override {
    void* p = heap_caps_malloc(size, MALLOC_CAP_SPIRAM);
    return p ? p : malloc(size);
  }
  void deallocate(void* p) override { heap_caps_free(p); }
  void* reallocate(void* p, size_t n) override {
    void* q = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM);
    return q ? q : realloc(p, n);
  }
};
static StreamAlloc s_alloc;

#define JR_BUF_BYTES 512u
#define IMPORT_ELEM_BYTES 8192u
#define IMPORT_MAX_ARCHIVE LS_MAX_ARCHIVE_SPOOLS

struct JsonReader {
  const LsImportStream* in;
  char buf[JR_BUF_BYTES];
  size_t pos, len;
  bool eof;
};

static int jrPeek(JsonReader* r) {
  if (r->pos >= r->len) {
    if (r->eof) return -1;
    r->len = r->in->read(r->in->ctx, r->buf, JR_BUF_BYTES);
    r->pos = 0;
    if (r->len == 0) { r->eof = true; return -1; }
  }
  return (unsigned char)r->buf[r->pos];
}

static int jrGet(JsonReader* r) {
  int c = jrPeek(r);
  if (c >= 0) r->pos++;
  return c;
}

static void jrSkipWs(JsonReader* r) {
  for (;;) {
    int c = jrPeek(r);
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t') r->pos++;
    else return;
  }
}

static bool jrSkipString(JsonReader* r) {
  if (jrGet(r) != '"') return false;
  for (;;) {
    int c = jrGet(r);
    if (c < 0) return false;
    if (c == '\\') {
      if (jrGet(r) < 0) return false;
      continue;
    }
    if (c == '"') return true;
  }
}

static bool jrSkipValue(JsonReader* r) {
  jrSkipWs(r);
  int c = jrPeek(r);
  if (c < 0) return false;
  if (c == '"') return jrSkipString(r);
  if (c == '{' || c == '[') {
    int depth = 0;
    bool in_str = false;
    for (;;) {
      int d = jrGet(r);
      if (d < 0) return false;
      if (in_str) {
        if (d == '\\') {
          if (jrGet(r) < 0) return false;
        } else if (d == '"') {
          in_str = false;
        }
      } else if (d == '"') {
        in_str = true;
      } else if (d == '{' || d == '[') {
        depth++;
      } else if (d == '}' || d == ']') {
        depth--;
        if (depth == 0) return true;
      }
    }
  }
  while ((c = jrPeek(r)) >= 0) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' ||
        c == '}' || c == ']') return true;
    r->pos++;
  }
  return true;
}

static void utf8Append(char* out, size_t cap, size_t* n, uint32_t cp) {
  char tmp[4];
  size_t k = 0;
  if (cp < 0x80) tmp[k++] = (char)cp;
  else if (cp < 0x800) {
    tmp[k++] = (char)(0xC0 | (cp >> 6));
    tmp[k++] = (char)(0x80 | (cp & 0x3F));
  } else {
    tmp[k++] = (char)(0xE0 | (cp >> 12));
    tmp[k++] = (char)(0x80 | ((cp >> 6) & 0x3F));
    tmp[k++] = (char)(0x80 | (cp & 0x3F));
  }
  for (size_t i = 0; i < k && *n + 1 < cap; i++) out[(*n)++] = tmp[i];
}

static int hexVal(int c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

static bool jrReadString(JsonReader* r, char* out, size_t cap) {
  size_t n = 0;
  if (cap == 0) return false;
  out[0] = '\0';
  jrSkipWs(r);
  if (jrGet(r) != '"') return false;
  for (;;) {
    int c = jrGet(r);
    if (c < 0) return false;
    if (c == '"') break;
    if (c == '\\') {
      int e = jrGet(r);
      if (e < 0) return false;
      switch (e) {
        case '"': case '\\': case '/': c = e; break;
        case 'b': c = '\b'; break;
        case 'f': c = '\f'; break;
        case 'n': c = '\n'; break;
        case 'r': c = '\r'; break;
        case 't': c = '\t'; break;
        case 'u': {
          uint32_t cp = 0;
          for (int i = 0; i < 4; i++) {
            int h = hexVal(jrGet(r));
            if (h < 0) return false;
            cp = (cp << 4) | (uint32_t)h;
          }
          // Surrogate pair: read the second \uXXXX when present.
          if (cp >= 0xD800 && cp <= 0xDBFF && jrPeek(r) == '\\') {
            size_t mark = r->pos;
            jrGet(r);
            if (jrPeek(r) == 'u') {
              jrGet(r);
              uint32_t lo = 0;
              bool ok = true;
              for (int i = 0; i < 4; i++) {
                int h = hexVal(jrGet(r));
                if (h < 0) { ok = false; break; }
                lo = (lo << 4) | (uint32_t)h;
              }
              if (ok && lo >= 0xDC00 && lo <= 0xDFFF)
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
              else r->pos = mark;
            } else r->pos = mark;
          }
          if (cp < 0x10000) utf8Append(out, cap, &n, cp);
          else {
            utf8Append(out, cap, &n, 0xD800 + ((cp - 0x10000) >> 10));
            utf8Append(out, cap, &n, 0xDC00 + (cp & 0x3FF));
          }
          continue;
        }
        default: return false;
      }
    }
    if (n + 1 < cap) out[n++] = (char)c;
  }
  out[n] = '\0';
  return true;
}

static long jrReadInt(JsonReader* r) {
  jrSkipWs(r);
  char b[16];
  size_t n = 0;
  int c = jrPeek(r);
  if (c == '-') { b[n++] = (char)jrGet(r); c = jrPeek(r); }
  while (c >= '0' && c <= '9' && n + 1 < sizeof(b)) {
    b[n++] = (char)jrGet(r);
    c = jrPeek(r);
  }
  b[n] = '\0';
  return n ? strtol(b, nullptr, 10) : -1;
}

static bool jrCapture(JsonReader* r, char* out, size_t cap, size_t* out_len) {
  jrSkipWs(r);
  int c = jrPeek(r);
  if (c < 0) return false;
  size_t n = 0;
  auto add = [&](int ch) -> bool {
    if (ch < 0 || n + 1 >= cap) return false;
    out[n++] = (char)ch;
    return true;
  };
  if (c == '"') {
    if (!add(jrGet(r))) return false;
    for (;;) {
      int d = jrGet(r);
      if (d < 0 || !add(d)) return false;
      if (d == '\\') {
        d = jrGet(r);
        if (d < 0 || !add(d)) return false;
      } else if (d == '"') {
        break;
      }
    }
  } else if (c == '{' || c == '[') {
    int depth = 0;
    bool in_str = false;
    for (;;) {
      int d = jrGet(r);
      if (d < 0 || !add(d)) return false;
      if (in_str) {
        if (d == '\\') {
          d = jrGet(r);
          if (d < 0 || !add(d)) return false;
        } else if (d == '"') in_str = false;
      } else if (d == '"') {
        in_str = true;
      } else if (d == '{' || d == '[') {
        depth++;
      } else if (d == '}' || d == ']') {
        depth--;
        if (depth == 0) break;
      }
    }
  } else {
    while ((c = jrPeek(r)) >= 0) {
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',' ||
          c == '}' || c == ']') break;
      if (!add(jrGet(r))) return false;
    }
  }
  out[n] = '\0';
  if (out_len) *out_len = n;
  return n > 0;
}

static bool jrObjectStart(JsonReader* r) {
  jrSkipWs(r);
  return jrGet(r) == '{';
}

// Next member key of an object: 1 member, 0 closing brace, -1 bad syntax.
static int jrMember(JsonReader* r, char* key, size_t kcap, bool* first) {
  jrSkipWs(r);
  int c = jrPeek(r);
  if (c == '}') { jrGet(r); return 0; }
  if (c < 0) return -1;
  if (!*first) {
    if (c != ',') return -1;
    jrGet(r);
    jrSkipWs(r);
  }
  *first = false;
  if (!jrReadString(r, key, kcap)) return -1;
  jrSkipWs(r);
  if (jrGet(r) != ':') return -1;
  jrSkipWs(r);
  return 1;
}

static bool jrArrayStart(JsonReader* r, bool* empty) {
  jrSkipWs(r);
  if (jrPeek(r) != '[') return false;
  jrGet(r);
  jrSkipWs(r);
  *empty = (jrPeek(r) == ']');
  if (*empty) jrGet(r);
  return true;
}

// After one element: consume ',' (more) or ']' (end).
static bool jrArrayNext(JsonReader* r, bool* more) {
  jrSkipWs(r);
  int c = jrPeek(r);
  if (c == ',') { jrGet(r); *more = true; return true; }
  if (c == ']') { jrGet(r); *more = false; return true; }
  return false;
}

// ------------------------------------------------------------
//  Per-element conversion (same rules as localImportFromJson)
// ------------------------------------------------------------

static void fail(char* err, size_t n, const char* field, int entry) {
  if (err && n) snprintf(err, n, "%s: entry %d", field, entry + 1);
}

static uint32_t parseTime(const char* s) {
  if (!s || !s[0]) return 0;
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return 0;
  if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  int yy = y - (mo <= 2);
  const int era = (yy >= 0 ? yy : yy - 399) / 400;
  const unsigned yoe = (unsigned)(yy - era * 400);
  const unsigned doy = (153u * (mo + (mo > 2 ? -3 : 9)) + 2u) / 5u + (unsigned)d - 1u;
  const unsigned doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
  const long days = (long)era * 146097L + (long)doe - 719468L;
  if (days < 0) return 0;
  const long sec = days * 86400L + h * 3600L + mi * 60L + se;
  return sec > 0 ? (uint32_t)sec : 0;
}

static void makeKey(const char* src, uint32_t salt, char out[LS_KEY_CHARS + 1]) {
  uint64_t h = 1469598103934665603ull ^ salt;
  for (const unsigned char* p = (const unsigned char*)(src ? src : ""); *p; p++) {
    h ^= *p; h *= 1099511628211ull;
  }
  lsKeyMake(h, out);
}

static void readExtra(LsExtra* ex, JsonObjectConst j) {
  lsExtraClear(ex);
  for (JsonPairConst kv : j) {
    const char* k = kv.key().c_str();
    if (!strcmp(k, "ss_key") || !strcmp(k, "ss_old_ids")) continue;
    if (strlen(k) > LS_EXTRA_KEY_MAX) continue;
    if (kv.value().is<const char*>()) lsExtraSet(ex, k, kv.value().as<const char*>());
  }
}

static void buildVendorFilter(JsonDocument& f) {
  JsonObject o = f.to<JsonObject>();
  o["id"] = true; o["name"] = true; o["empty_spool_weight"] = true; o["extra"] = true;
}

static void buildFilamentFilter(JsonDocument& f) {
  JsonObject o = f.to<JsonObject>();
  for (const char* k : { "id", "name", "material", "density", "diameter", "price",
                         "weight", "spool_weight", "settings_extruder_temp", "settings_bed_temp",
                         "color_hex", "multi_color_hexes", "multi_color_direction",
                         "article_number", "external_id", "extra" }) o[k] = true;
  o["vendor"]["id"] = true;
}

static void buildSpoolFilter(JsonDocument& f) {
  JsonObject o = f.to<JsonObject>();
  for (const char* k : { "id", "remaining_weight", "initial_weight", "spool_weight",
                         "registered", "first_used", "last_used", "archived", "location",
                         "lot_nr", "extra", "tags" }) o[k] = true;
  o["tags"][0]["uid"] = true;
  o["tags"][0]["format"] = true;
  o["filament"]["id"] = true;
}

static void buildFieldFilter(JsonDocument& f) {
  JsonObject o = f.to<JsonObject>();
  for (const char* k : { "id", "target", "key", "name", "field_type", "default_value" }) o[k] = true;
}

static void buildArchiveFilter(JsonDocument& f) {
  JsonObject o = f.to<JsonObject>();
  for (const char* k : { "id", "remaining_weight", "initial_weight", "spool_weight",
                         "registered", "first_used", "last_used", "archived", "location",
                         "lot_nr", "extra", "tags" }) o[k] = true;
  o["tags"][0]["uid"] = true;
  o["tags"][0]["format"] = true;
  o["filament"]["id"] = true;
  for (const char* k : { "name", "material", "density", "diameter", "weight", "spool_weight",
                         "article_number", "external_id", "color_hex", "multi_color_hexes",
                         "multi_color_direction", "extra" }) o["filament"][k] = true;
  o["filament"]["vendor"]["id"] = true;
  o["filament"]["vendor"]["name"] = true;
  o["filament"]["vendor"]["empty_spool_weight"] = true;
  o["filament"]["vendor"]["extra"] = true;
}

static bool addVendorElem(LsStore* st, JsonObjectConst vj, int i, char* err, size_t en) {
  LsVendorRec v = {};
  v.id = (uint32_t)(vj["id"] | 0);
  if (!v.id) { fail(err, en, "vendor.id", i); return false; }
  const char* key = vj["extra"]["ss_key"] | vj["ss_key"] | "";
  if (key[0]) snprintf(v.ss_key, sizeof(v.ss_key), "%s", key);
  else makeKey(vj["name"] | "", v.id * 31u + 7u, v.ss_key);
  snprintf(v.name, sizeof(v.name), "%s", vj["name"] | "");
  if (vj["empty_spool_weight"].is<float>()) {
    v.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT;
    v.empty_spool_weight = vj["empty_spool_weight"] | 0.0f;
  }
  if (vj["extra"].is<JsonObjectConst>()) readExtra(&v.extra, vj["extra"].as<JsonObjectConst>());
  if (lsStoreAddVendor(st, v) != LS_OK) { fail(err, en, "vendor", i); return false; }
  return true;
}

static bool addFilamentElem(LsStore* st, JsonObjectConst fj, int i, char* err, size_t en) {
  LsFilamentRec f = {};
  f.id = (uint32_t)(fj["id"] | 0);
  if (!f.id) { fail(err, en, "filament.id", i); return false; }
  const char* key = fj["extra"]["ss_key"] | "";
  if (key[0]) snprintf(f.ss_key, sizeof(f.ss_key), "%s", key);
  else makeKey(fj["name"] | "", f.id * 37u + 11u, f.ss_key);
  f.vendor_id = (uint32_t)(fj["vendor"]["id"] | 0);
  snprintf(f.name, sizeof(f.name), "%s", fj["name"] | "");
  snprintf(f.material, sizeof(f.material), "%s", fj["material"] | "");
  snprintf(f.article_number, sizeof(f.article_number), "%s", fj["article_number"] | "");
  snprintf(f.external_id, sizeof(f.external_id), "%s", fj["external_id"] | "");
  snprintf(f.color_hex, sizeof(f.color_hex), "%s", fj["color_hex"] | "");
  snprintf(f.multi_color_hexes, sizeof(f.multi_color_hexes), "%s", fj["multi_color_hexes"] | "");
  snprintf(f.multi_color_direction, sizeof(f.multi_color_direction), "%s", fj["multi_color_direction"] | "");
  f.density = fj["density"] | 0.0f;
  f.diameter = fj["diameter"] | 1.75f;
  if (fj["price"].is<float>()) { f.valid |= LS_FILV_PRICE; f.price = fj["price"] | 0.0f; }
  if (fj["weight"].is<float>()) { f.valid |= LS_FILV_WEIGHT; f.weight = fj["weight"] | 0.0f; }
  if (fj["spool_weight"].is<float>()) { f.valid |= LS_FILV_SPOOL_WEIGHT; f.spool_weight = fj["spool_weight"] | 0.0f; }
  if (fj["settings_extruder_temp"].is<int>()) { f.valid |= LS_FILV_EXTRUDER_TEMP; f.extruder_temp = (int16_t)(fj["settings_extruder_temp"] | 0); }
  if (fj["settings_bed_temp"].is<int>()) { f.valid |= LS_FILV_BED_TEMP; f.bed_temp = (int16_t)(fj["settings_bed_temp"] | 0); }
  if (fj["extra"].is<JsonObjectConst>()) readExtra(&f.extra, fj["extra"].as<JsonObjectConst>());
  if (lsStoreAddFilament(st, f) != LS_OK) { fail(err, en, "filament", i); return false; }
  return true;
}

static bool addSpoolElem(LsStore* st, JsonObjectConst sj, int i, char* err, size_t en) {
  LsSpoolRec s = {};
  s.id = (uint32_t)(sj["id"] | 0);
  if (!s.id) { fail(err, en, "spool.id", i); return false; }
  const char* key = sj["extra"]["ss_key"] | "";
  if (key[0]) snprintf(s.ss_key, sizeof(s.ss_key), "%s", key);
  else makeKey(sj["id"] | "", s.id * 41u + 13u, s.ss_key);
  const uint32_t fil_id = (uint32_t)(sj["filament"]["id"] | 0);
  if (fil_id) { s.filament_id = fil_id; s.valid |= LS_SPV_FILAMENT; }
  if (sj["remaining_weight"].is<float>()) { s.valid |= LS_SPV_REMAINING; s.remaining_weight = sj["remaining_weight"] | 0.0f; }
  if (sj["initial_weight"].is<float>()) { s.valid |= LS_SPV_INITIAL; s.initial_weight = sj["initial_weight"] | 0.0f; }
  if (sj["spool_weight"].is<float>()) { s.valid |= LS_SPV_SPOOL_WEIGHT; s.spool_weight = sj["spool_weight"] | 0.0f; }
  s.registered = parseTime(sj["registered"] | ""); if (s.registered) s.valid |= LS_SPV_REGISTERED;
  s.first_used = parseTime(sj["first_used"] | ""); if (s.first_used) s.valid |= LS_SPV_FIRST_USED;
  s.last_used = parseTime(sj["last_used"] | ""); if (s.last_used) s.valid |= LS_SPV_LAST_USED;
  s.archived = (sj["archived"] | false) ? 1 : 0;
  snprintf(s.location, sizeof(s.location), "%s", sj["location"] | "");
  snprintf(s.lot_nr, sizeof(s.lot_nr), "%s", sj["lot_nr"] | "");
  for (JsonObjectConst tj : sj["tags"].as<JsonArrayConst>()) {
    if (s.tag_count >= LS_MAX_TAGS_PER_SPOOL) break;
    const char* uid = tj["uid"] | "";
    if (!uid[0]) continue;
    snprintf(s.tags[s.tag_count].uid, sizeof(s.tags[s.tag_count].uid), "%s", uid);
    s.tags[s.tag_count].format = strcmp(tj["format"] | "", "bambu") == 0 ? LS_TAGFMT_BAMBU : LS_TAGFMT_NTAG;
    s.tag_count++;
  }
  if (sj["extra"].is<JsonObjectConst>()) readExtra(&s.extra, sj["extra"].as<JsonObjectConst>());
  if (lsStoreAddSpool(st, s) != LS_OK) { fail(err, en, "spool", i); return false; }
  return true;
}

static bool addFieldElem(LsStore* st, JsonObjectConst dj, int i, char* err, size_t en) {
  LsFieldDef fd = {};
  fd.id = (uint32_t)(dj["id"] | (i + 1));
  const char* tg = dj["target"] | "spool";
  fd.target = !strcmp(tg, "filament") ? LS_TYPE_FILAMENT :
              !strcmp(tg, "vendor") ? LS_TYPE_VENDOR : LS_TYPE_SPOOL;
  snprintf(fd.key, sizeof(fd.key), "%s", dj["key"] | "");
  snprintf(fd.name, sizeof(fd.name), "%s", dj["name"] | "");
  const char* ft = dj["field_type"] | "text";
  fd.field_type = !strcmp(ft, "int") ? LS_FT_INT : !strcmp(ft, "float") ? LS_FT_FLOAT :
                  !strcmp(ft, "bool") ? LS_FT_BOOL : LS_FT_TEXT;
  snprintf(fd.default_value, sizeof(fd.default_value), "%s", dj["default_value"] | "");
  if (!fd.key[0]) { fail(err, en, "field.key", i); return false; }
  if (lsStoreAddFieldDef(st, fd) != LS_OK) { fail(err, en, "field", i); return false; }
  return true;
}

// Fills one archive record the same way the in-memory import does.
static void archiveRecord(JsonObjectConst sj, LsSpoolRec& s, LsFilamentRec& fil, LsVendorRec& ven) {
  s.id = (uint32_t)(sj["id"] | 0);
  const char* key = sj["extra"]["ss_key"] | "";
  if (key[0]) snprintf(s.ss_key, sizeof(s.ss_key), "%s", key);
  else makeKey(sj["id"] | "", s.id * 43u + 17u, s.ss_key);
  JsonObjectConst fj = sj["filament"].as<JsonObjectConst>();
  fil.id = (uint32_t)(fj["id"] | 0);
  if (fil.id) {
    const char* fk = fj["extra"]["ss_key"] | "";
    if (fk[0]) snprintf(fil.ss_key, sizeof(fil.ss_key), "%s", fk);
    else makeKey(fj["name"] | "", fil.id * 47u + 19u, fil.ss_key);
    snprintf(fil.name, sizeof(fil.name), "%s", fj["name"] | "");
    snprintf(fil.material, sizeof(fil.material), "%s", fj["material"] | "");
    snprintf(fil.article_number, sizeof(fil.article_number), "%s", fj["article_number"] | "");
    snprintf(fil.external_id, sizeof(fil.external_id), "%s", fj["external_id"] | "");
    snprintf(fil.color_hex, sizeof(fil.color_hex), "%s", fj["color_hex"] | "");
    snprintf(fil.multi_color_hexes, sizeof(fil.multi_color_hexes), "%s", fj["multi_color_hexes"] | "");
    snprintf(fil.multi_color_direction, sizeof(fil.multi_color_direction), "%s", fj["multi_color_direction"] | "");
    fil.density = fj["density"] | 0.0f;
    fil.diameter = fj["diameter"] | 1.75f;
    if (fj["weight"].is<float>()) { fil.valid |= LS_FILV_WEIGHT; fil.weight = fj["weight"] | 0.0f; }
    if (fj["spool_weight"].is<float>()) { fil.valid |= LS_FILV_SPOOL_WEIGHT; fil.spool_weight = fj["spool_weight"] | 0.0f; }
    JsonObjectConst vj = fj["vendor"].as<JsonObjectConst>();
    ven.id = (uint32_t)(vj["id"] | 0);
    if (ven.id) {
      const char* vk = vj["extra"]["ss_key"] | "";
      if (vk[0]) snprintf(ven.ss_key, sizeof(ven.ss_key), "%s", vk);
      else makeKey(vj["name"] | "", ven.id * 53u + 23u, ven.ss_key);
      snprintf(ven.name, sizeof(ven.name), "%s", vj["name"] | "");
      if (vj["empty_spool_weight"].is<float>()) {
        ven.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT;
        ven.empty_spool_weight = vj["empty_spool_weight"] | 0.0f;
      }
    }
    fil.vendor_id = ven.id;
  }
  s.filament_id = fil.id;
  if (fil.id) s.valid |= LS_SPV_FILAMENT;
  if (sj["remaining_weight"].is<float>()) { s.valid |= LS_SPV_REMAINING; s.remaining_weight = sj["remaining_weight"] | 0.0f; }
  if (sj["initial_weight"].is<float>()) { s.valid |= LS_SPV_INITIAL; s.initial_weight = sj["initial_weight"] | 0.0f; }
  if (sj["spool_weight"].is<float>()) { s.valid |= LS_SPV_SPOOL_WEIGHT; s.spool_weight = sj["spool_weight"] | 0.0f; }
  s.registered = parseTime(sj["registered"] | ""); if (s.registered) s.valid |= LS_SPV_REGISTERED;
  s.first_used = parseTime(sj["first_used"] | ""); if (s.first_used) s.valid |= LS_SPV_FIRST_USED;
  s.last_used = parseTime(sj["last_used"] | ""); if (s.last_used) s.valid |= LS_SPV_LAST_USED;
  s.archived = 1;
  snprintf(s.location, sizeof(s.location), "%s", sj["location"] | "");
  snprintf(s.lot_nr, sizeof(s.lot_nr), "%s", sj["lot_nr"] | "");
  for (JsonObjectConst tj : sj["tags"].as<JsonArrayConst>()) {
    if (s.tag_count >= LS_MAX_TAGS_PER_SPOOL) break;
    const char* uid = tj["uid"] | "";
    if (!uid[0]) continue;
    snprintf(s.tags[s.tag_count].uid, sizeof(s.tags[s.tag_count].uid), "%s", uid);
    s.tags[s.tag_count].format = strcmp(tj["format"] | "", "bambu") == 0 ? LS_TAGFMT_BAMBU : LS_TAGFMT_NTAG;
    s.tag_count++;
  }
}

struct ElemParse {
  JsonReader* r;
  JsonDocument* doc;
  const JsonDocument* filter;
  char* elem;
  char* err;
  size_t en;
};

static bool parseElem(ElemParse& p) {
  size_t len = 0;
  if (!jrCapture(p.r, p.elem, IMPORT_ELEM_BYTES, &len)) {
    if (p.err && p.en) snprintf(p.err, p.en, "json");
    return false;
  }
  p.doc->clear();
  if (deserializeJson(*p.doc, p.elem, len, DeserializationOption::Filter(*p.filter)) !=
      DeserializationError::Ok) {
    if (p.err && p.en) snprintf(p.err, p.en, "json");
    return false;
  }
  return true;
}

static bool processArray(ElemParse& p,
                         bool (*add)(LsStore*, JsonObjectConst, int, char*, size_t),
                         LsStore* st) {
  bool empty = false;
  if (!jrArrayStart(p.r, &empty)) {
    if (p.err && p.en) snprintf(p.err, p.en, "json");
    return false;
  }
  if (empty) return true;
  bool more = true;
  int i = 0;
  while (more) {
    if (!parseElem(p)) return false;
    if (!add(st, p.doc->as<JsonObjectConst>(), i, p.err, p.en)) return false;
    i++;
    if (!jrArrayNext(p.r, &more)) {
      if (p.err && p.en) snprintf(p.err, p.en, "json");
      return false;
    }
  }
  return true;
}

// Pass 1: store + archive id/key validation.
static LsStatus streamPass1(const LsImportStream& in, LsStorage* dev, char* err, size_t en,
                            LsStore** out_store) {
  (void)dev;
  JsonReader r = { &in, {}, 0, 0, false };
  JsonDocument fVendor, fFil, fSpool, fField, fArchive;
  buildVendorFilter(fVendor); buildFilamentFilter(fFil); buildSpoolFilter(fSpool);
  buildFieldFilter(fField); buildArchiveFilter(fArchive);
  JsonDocument doc(&s_alloc);
  char* elem = (char*)heap_caps_malloc(IMPORT_ELEM_BYTES, MALLOC_CAP_SPIRAM);
  if (!elem) { if (err && en) snprintf(err, en, "LS-14"); return LS_ERR_FULL; }
  ElemParse ep = { &r, &doc, nullptr, elem, err, en };
  char inv[LS_INV_ID_CHARS + 1] = "";
  bool have_ver = false, have_inv = false;
  bool saw_vendors = false, saw_filaments = false, saw_spools = false;
  LsStore* st = nullptr;
  uint32_t* ids = nullptr;
  char (*keys)[LS_KEY_CHARS + 1] = nullptr;
  uint32_t arch_n = 0;
  bool ok = false;
  char key[32];
  auto cleanup = [&]() {
    if (ids) heap_caps_free(ids);
    if (keys) heap_caps_free(keys);
    heap_caps_free(elem);
  };
  bool first = true;
  if (!jrObjectStart(&r)) { if (err && en) snprintf(err, en, "json"); goto done; }
  for (;;) {
    const int member = jrMember(&r, key, sizeof(key), &first);
    if (member == 0) break;
    if (member < 0) { if (err && en) snprintf(err, en, "json"); goto done; }
    if (!strcmp(key, "format_version")) {
      long v = jrReadInt(&r);
      if (v != (long)LS_FORMAT_VERSION) { if (err && en) snprintf(err, en, "format_version"); goto done; }
      have_ver = true;
    } else if (!strcmp(key, "inventory_id")) {
      if (!jrReadString(&r, inv, sizeof(inv)) || strlen(inv) != LS_INV_ID_CHARS) {
        if (err && en) snprintf(err, en, "inventory_id"); goto done;
      }
      have_inv = true;
    } else if (!strcmp(key, "vendors") || !strcmp(key, "filaments") ||
               !strcmp(key, "spools") || !strcmp(key, "field_definitions") ||
               !strcmp(key, "archive")) {
      if (!have_ver || !have_inv) { if (err && en) snprintf(err, en, "json"); goto done; }
      if (!st) {
        st = (LsStore*)heap_caps_malloc(sizeof(LsStore), MALLOC_CAP_SPIRAM);
        if (!st) st = (LsStore*)malloc(sizeof(LsStore));
        if (!st) { if (err && en) snprintf(err, en, "LS-14"); goto done; }
        memset(st, 0, sizeof(LsStore));
        lsStoreInit(st, inv, 0);
      }
      if (!strcmp(key, "vendors")) {
        saw_vendors = true;
        ep.filter = &fVendor;
        if (!processArray(ep, addVendorElem, st)) goto done;
      } else if (!strcmp(key, "filaments")) {
        saw_filaments = true;
        ep.filter = &fFil;
        if (!processArray(ep, addFilamentElem, st)) goto done;
      } else if (!strcmp(key, "spools")) {
        saw_spools = true;
        ep.filter = &fSpool;
        if (!processArray(ep, addSpoolElem, st)) goto done;
      } else if (!strcmp(key, "field_definitions")) {
        ep.filter = &fField;
        if (!processArray(ep, addFieldElem, st)) goto done;
      } else {
        // Archive ids and keys are validated before the archive file is touched.
        if (!ids) {
          ids = (uint32_t*)heap_caps_malloc(IMPORT_MAX_ARCHIVE * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
          keys = (char (*)[LS_KEY_CHARS + 1])heap_caps_malloc(
              IMPORT_MAX_ARCHIVE * (LS_KEY_CHARS + 1), MALLOC_CAP_SPIRAM);
          if (!ids || !keys) { if (err && en) snprintf(err, en, "LS-14"); goto done; }
        }
        bool empty = false;
        if (!jrArrayStart(&r, &empty)) { if (err && en) snprintf(err, en, "json"); goto done; }
        bool more = !empty;
        int ai = 0;
        ep.filter = &fArchive;
        while (more) {
          if (!parseElem(ep)) goto done;
          JsonObjectConst sj = doc.as<JsonObjectConst>();
          const uint32_t id = (uint32_t)(sj["id"] | 0);
          if (!id) { fail(err, en, "archive.id", ai); goto done; }
          const char* k = sj["extra"]["ss_key"] | "";
          char kk[LS_KEY_CHARS + 1] = "";
          if (k[0]) {
            if (strlen(k) != LS_KEY_CHARS) { fail(err, en, "archive.ss_key", ai); goto done; }
            snprintf(kk, sizeof(kk), "%s", k);
          }
          if ((uint32_t)ai >= IMPORT_MAX_ARCHIVE) {
            if (err && en) snprintf(err, en, "archive");
            *out_store = nullptr;
            if (st) heap_caps_free(st);
            cleanup();
            return LS_ERR_ARCHIVE_FULL;
          }
          for (int j = 0; j < ai; j++) {
            if (ids[j] == id) { fail(err, en, "archive.id", ai); goto done; }
            if (kk[0] && strncmp(keys[j], kk, LS_KEY_CHARS) == 0) {
              fail(err, en, "archive", ai); goto done;
            }
          }
          ids[ai] = id;
          memcpy(keys[ai], kk, LS_KEY_CHARS);
          keys[ai][LS_KEY_CHARS] = '\0';
          ai++;
          arch_n = (uint32_t)ai;
          if (!jrArrayNext(&r, &more)) { if (err && en) snprintf(err, en, "json"); goto done; }
        }
      }
    } else {
      if (!jrSkipValue(&r)) { if (err && en) snprintf(err, en, "json"); goto done; }
    }
  }
  jrSkipWs(&r);
  if (jrPeek(&r) >= 0) { if (err && en) snprintf(err, en, "json"); goto done; }
  if (!have_ver || !have_inv) { if (err && en) snprintf(err, en, "json"); goto done; }
  if (!saw_vendors || !saw_filaments || !saw_spools) {
    if (err && en) snprintf(err, en, "lists");
    goto done;
  }
  if (!st) {
    st = (LsStore*)heap_caps_malloc(sizeof(LsStore), MALLOC_CAP_SPIRAM);
    if (!st) st = (LsStore*)malloc(sizeof(LsStore));
    if (!st) { if (err && en) snprintf(err, en, "LS-14"); goto done; }
    memset(st, 0, sizeof(LsStore));
    lsStoreInit(st, inv, 0);
  }
  (void)arch_n;
  *out_store = st;
  st = nullptr;
  ok = true;
done:
  if (!ok && st) heap_caps_free(st);
  cleanup();
  return ok ? LS_OK : LS_ERR_BAD_ARG;
}

// Pass 2: rewrite the archive records from the same file.
static LsStatus streamPass2(const LsImportStream& in, LsStorage* dev, char* err, size_t en) {
  if (!in.rewind || !in.rewind(in.ctx)) {
    if (err && en) snprintf(err, en, "rewind");
    return LS_ERR_IO;
  }
  JsonReader r = { &in, {}, 0, 0, false };
  JsonDocument filter;
  buildArchiveFilter(filter);
  JsonDocument doc(&s_alloc);
  char* elem = (char*)heap_caps_malloc(IMPORT_ELEM_BYTES, MALLOC_CAP_SPIRAM);
  if (!elem) { if (err && en) snprintf(err, en, "LS-14"); return LS_ERR_FULL; }
  ElemParse ep = { &r, &doc, &filter, elem, err, en };
  char key[32];
  bool saw_archive = false;
  char* status = nullptr;
  LsStatus result = LS_OK;
  bool first = true;
  if (!jrObjectStart(&r)) { if (err && en) snprintf(err, en, "json"); result = LS_ERR_CORRUPT; goto done; }
  for (;;) {
    const int member = jrMember(&r, key, sizeof(key), &first);
    if (member == 0) break;
    if (member < 0) { if (err && en) snprintf(err, en, "json"); result = LS_ERR_CORRUPT; goto done; }
    if (strcmp(key, "archive") != 0) {
      if (!jrSkipValue(&r)) { if (err && en) snprintf(err, en, "json"); result = LS_ERR_CORRUPT; goto done; }
      continue;
    }
    saw_archive = true;
    if (dev) {
      result = lsStorageArchiveReset(dev);
      if (result != LS_OK) { if (err && en) snprintf(err, en, "archive reset"); goto done; }
    }
    bool empty = false;
    if (!jrArrayStart(&r, &empty)) { if (err && en) snprintf(err, en, "json"); result = LS_ERR_CORRUPT; goto done; }
    bool more = !empty;
    int ai = 0;
    while (more) {
      if (!parseElem(ep)) {
        result = LS_ERR_CORRUPT; goto done;
      }
      LsSpoolRec s = {};
      LsFilamentRec fil = {};
      LsVendorRec ven = {};
      JsonObjectConst sj = doc.as<JsonObjectConst>();
      archiveRecord(sj, s, fil, ven);
      if (!s.id) { fail(err, en, "archive.id", ai); result = LS_ERR_BAD_ARG; goto done; }
      if (dev) {
        const LsStatus ast = lsStorageArchiveBatchAdd(dev, s, fil, ven);
        if (ast == LS_ERR_ARCHIVE_FULL) {
          if (err && en) snprintf(err, en, "archive.%d: full", ai + 1);
          result = LS_ERR_ARCHIVE_FULL; goto done;
        }
        if (ast != LS_OK) {
          fail(err, en, "archive", ai); result = ast; goto done;
        }
      }
      ai++;
      if (!jrArrayNext(&r, &more)) { if (err && en) snprintf(err, en, "json"); result = LS_ERR_CORRUPT; goto done; }
    }
    if (dev) {
      const LsStatus cst = lsStorageArchiveBatchCommit(dev);
      if (cst != LS_OK) { if (err && en) snprintf(err, en, "archive commit"); result = cst; goto done; }
    }
  }
  jrSkipWs(&r);
  if (jrPeek(&r) >= 0) { if (err && en) snprintf(err, en, "json"); result = LS_ERR_CORRUPT; goto done; }
  if (!saw_archive && dev) {
    const LsStatus rst = lsStorageArchiveReset(dev);
    if (rst != LS_OK) { if (err && en) snprintf(err, en, "archive reset"); result = rst; }
  }
done:
  heap_caps_free(elem);
  (void)status;
  return result;
}

LsStatus localImportFromStream(const LsImportStream& in, LsStorage* dev, char* err,
                               size_t err_size, LsStore** out_store) {
  if (!out_store || !in.read) return LS_ERR_BAD_ARG;
  *out_store = nullptr;
  if (err && err_size) err[0] = '\0';
  LsStore* st = nullptr;
  const LsStatus p1 = streamPass1(in, dev, err, err_size, &st);
  if (p1 != LS_OK) return p1;
  const LsStatus p2 = streamPass2(in, dev, err, err_size);
  if (p2 != LS_OK) {
    if (st) heap_caps_free(st);
    return p2;
  }
  *out_store = st;
  return LS_OK;
}
