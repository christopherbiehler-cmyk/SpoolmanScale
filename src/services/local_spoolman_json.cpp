#include "services/local_spoolman_json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void jwInit(Jw* w, char* buf, size_t cap) {
  w->buf = buf;
  w->cap = cap;
  w->pos = 0;
  w->ok = cap > 0;
  if (w->ok) buf[0] = '\0';
}

void jwRaw(Jw* w, const char* s) {
  const size_t n = strlen(s);
  if (!w->ok || w->pos + n >= w->cap) { w->ok = false; return; }
  memcpy(w->buf + w->pos, s, n);
  w->pos += n;
  w->buf[w->pos] = '\0';
}

void jwCh(Jw* w, char c) {
  if (!w->ok || w->pos + 1 >= w->cap) { w->ok = false; return; }
  w->buf[w->pos++] = c;
  w->buf[w->pos] = '\0';
}

void jwStr(Jw* w, const char* s) {
  if (!s) s = "";
  jwCh(w, '"');
  for (const unsigned char* p = (const unsigned char*)s; *p; p++) {
    switch (*p) {
      case '"': jwRaw(w, "\\\""); break;
      case '\\': jwRaw(w, "\\\\"); break;
      case '\n': jwRaw(w, "\\n"); break;
      case '\r': jwRaw(w, "\\r"); break;
      case '\t': jwRaw(w, "\\t"); break;
      default:
        if (*p < 0x20) {
          char h[8];
          snprintf(h, sizeof(h), "\\u%04x", (unsigned)*p);
          jwRaw(w, h);
        } else {
          jwCh(w, (char)*p);
        }
    }
  }
  jwCh(w, '"');
}

void jwU(Jw* w, uint32_t v) {
  char h[16];
  snprintf(h, sizeof(h), "%u", (unsigned)v);
  jwRaw(w, h);
}

void jwI(Jw* w, int32_t v) {
  char h[16];
  snprintf(h, sizeof(h), "%d", (int)v);
  jwRaw(w, h);
}

void jwF(Jw* w, float v) {
  char h[24];
  snprintf(h, sizeof(h), "%g", (double)v);
  jwRaw(w, h);
}

// ISO 8601 UTC "YYYY-MM-DDTHH:MM:SSZ" from epoch seconds; 0 -> null.
static void isoTime(uint32_t epoch, char out[24]) {
  out[0] = '\0';
  if (epoch == 0) return;
  const uint32_t days = epoch / 86400u;
  const uint32_t sec = epoch % 86400u;
  uint32_t z = days + 719468u;
  const uint32_t era = (z >= 146097u) ? z / 146097u : 0u;
  const uint32_t doe = z - era * 146097u;
  const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
  const uint32_t y = yoe + era * 400u;
  const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
  const uint32_t mp = (5u * doy + 2u) / 153u;
  const uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
  const uint32_t m = mp < 10 ? mp + 3 : mp - 9;
  const uint32_t yy = y + (m <= 2);
  const uint32_t hh = sec / 3600u, mm = (sec % 3600u) / 60u, ss = sec % 60u;
  snprintf(out, 24, "%04u-%02u-%02uT%02u:%02u:%02uZ",
           (unsigned)yy, (unsigned)m, (unsigned)d, (unsigned)hh, (unsigned)mm, (unsigned)ss);
}

void jwDate(Jw* w, uint32_t epoch) {
  char h[24];
  isoTime(epoch, h);
  if (h[0]) jwStr(w, h);
  else jwRaw(w, "null");
}

const char* lsFieldTypeName(uint8_t ft) {
  switch (ft) {
    case LS_FT_INT: return "integer";
    case LS_FT_FLOAT: return "float";
    case LS_FT_BOOL: return "boolean";
    case LS_FT_INT_RANGE: return "integer_range";
    case LS_FT_FLOAT_RANGE: return "float_range";
    case LS_FT_DATETIME: return "datetime";
    case LS_FT_CHOICE: return "choice";
    default: return "text";
  }
}

uint8_t lsFieldTypeFromName(const char* name) {
  if (!name) return LS_FT_TEXT;
  if (!strcmp(name, "integer") || !strcmp(name, "int")) return LS_FT_INT;
  if (!strcmp(name, "float")) return LS_FT_FLOAT;
  if (!strcmp(name, "boolean") || !strcmp(name, "bool")) return LS_FT_BOOL;
  if (!strcmp(name, "integer_range")) return LS_FT_INT_RANGE;
  if (!strcmp(name, "float_range")) return LS_FT_FLOAT_RANGE;
  if (!strcmp(name, "datetime")) return LS_FT_DATETIME;
  if (!strcmp(name, "choice")) return LS_FT_CHOICE;
  return LS_FT_TEXT;
}

static void jwNullableColor(Jw* w, const char* s) {
  if (!s || !s[0]) { jwRaw(w, "null"); return; }
  const char* p = s;
  if (*p == '#') p++;
  char out[24]; size_t o = 0;
  for (; *p && o + 1 < sizeof(out); p++) {
    char c = *p;
    if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
    out[o++] = c;
  }
  out[o] = '\0';
  jwStr(w, out);
}

static void jwNullableColorList(Jw* w, const char* s) {
  if (!s || !s[0]) { jwRaw(w, "null"); return; }
  char out[160]; size_t o = 0;
  for (const char* p = s; *p && o + 1 < sizeof(out); p++) {
    char c = *p;
    if (c == ' ' || c == '#') continue;
    if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
    out[o++] = c;
  }
  out[o] = '\0';
  jwStr(w, out);
}

// ------------------------------------------------------------
//  Extra fields (Spoolman stores JSON-encoded strings)
// ------------------------------------------------------------

static void jwExtra(Jw* w, const LsExtra& e, const char* ss_key, const uint32_t* old_ids, uint8_t old_count) {
  jwCh(w, '{');
  bool first = true;
  if (ss_key && ss_key[0]) {
    jwStr(w, "ss_key"); jwCh(w, ':'); jwStr(w, ss_key);
    first = false;
  }
  if (old_ids && old_count) {
    char list[128] = "";
    for (uint8_t i = 0; i < old_count && i < LS_MAX_OLD_IDS; i++) {
      char h[12];
      snprintf(h, sizeof(h), "%s%u", i ? "," : "", (unsigned)old_ids[i]);
      strncat(list, h, sizeof(list) - strlen(list) - 1);
    }
    if (!first) jwCh(w, ',');
    jwStr(w, "ss_old_ids"); jwCh(w, ':'); jwStr(w, list);
    first = false;
  }
  size_t pos = 0;
  const uint8_t* d = e.data;
  while (pos < e.len) {
    const size_t kl = d[pos++];
    if (pos + kl + 2 > e.len) break;
    const char* kp = (const char*)(d + pos);
    pos += kl;
    const size_t vl = (size_t)d[pos] | ((size_t)d[pos + 1] << 8);
    pos += 2;
    if (pos + vl > e.len) break;
    char key[LS_EXTRA_KEY_MAX + 1u];
    char val[LS_EXTRA_VALUE_MAX + 1u];
    const size_t kn = kl > LS_EXTRA_KEY_MAX ? LS_EXTRA_KEY_MAX : kl;
    const size_t vn = vl > LS_EXTRA_VALUE_MAX ? LS_EXTRA_VALUE_MAX : vl;
    memcpy(key, kp, kn); key[kn] = '\0';
    memcpy(val, d + pos, vn); val[vn] = '\0';
    pos += vl;
    if (!first) jwCh(w, ',');
    jwStr(w, key); jwCh(w, ':');
    jwStr(w, val);
    first = false;
  }
  jwCh(w, '}');
}

// ------------------------------------------------------------
//  Tags
// ------------------------------------------------------------

static void jwTagList(Jw* w, const LsStore* store, uint8_t owner_type, uint32_t owner_id) {
  jwCh(w, '[');
  bool first = true;
  if (store) {
    for (uint32_t i = 0; i < LS_MAX_TAGS; i++) {
      const LsTagRec* t = &store->tags[i];
      if (!t->uid_len || t->owner_type != owner_type || t->owner_id != owner_id) continue;
      char uid[LS_UID_CHARS_MAX + 1u];
      lsUidUnpack(t->uid, t->uid_len, uid, sizeof(uid));
      if (!first) jwCh(w, ',');
      first = false;
      jwCh(w, '{');
      jwStr(w, "uid"); jwCh(w, ':'); jwStr(w, uid); jwCh(w, ',');
      jwStr(w, "format"); jwCh(w, ':'); jwStr(w, t->format); jwCh(w, ',');
      jwStr(w, "added"); jwCh(w, ':'); jwDate(w, t->added);
      jwCh(w, '}');
    }
  }
  jwCh(w, ']');
}

// ------------------------------------------------------------
//  Records to JSON
// ------------------------------------------------------------

static void jwKey(Jw* w, bool* first, const char* key) {
  if (!*first) jwCh(w, ',');
  *first = false;
  jwStr(w, key);
  jwCh(w, ':');
}

static void jwOptStr(Jw* w, bool* first, const char* key, const char* val) {
  if (!val || !val[0]) return;
  jwKey(w, first, key);
  jwStr(w, val);
}

static void jwOptColor(Jw* w, bool* first, const char* key, const char* val) {
  if (!val || !val[0]) return;
  jwKey(w, first, key);
  jwNullableColor(w, val);
}

static void jwOptColorList(Jw* w, bool* first, const char* key, const char* val) {
  if (!val || !val[0]) return;
  jwKey(w, first, key);
  jwNullableColorList(w, val);
}

static void jwOptNum(Jw* w, bool* first, const char* key, bool present, float val) {
  if (!present) return;
  jwKey(w, first, key);
  jwF(w, val);
}

static void jwOptInt(Jw* w, bool* first, const char* key, bool present, int32_t val) {
  if (!present) return;
  jwKey(w, first, key);
  jwI(w, val);
}

void jwVendor(Jw* w, const LsVendorRec& v, const LsJsonCtx* jc) {
  bool first = true;
  jwCh(w, '{');
  jwKey(w, &first, "id"); jwU(w, v.id);
  jwKey(w, &first, "registered"); jwDate(w, v.updated_at);
  jwKey(w, &first, "name"); jwStr(w, v.name);
  if (jc && jc->vendor_comment && jc->vendor_comment[0]) {
    jwKey(w, &first, "comment"); jwStr(w, jc->vendor_comment);
  }
  jwOptNum(w, &first, "empty_spool_weight", (v.valid & LS_VENV_EMPTY_SPOOL_WEIGHT) != 0,
           v.empty_spool_weight);
  jwOptStr(w, &first, "external_id", v.external_id);
  jwKey(w, &first, "extra"); jwExtra(w, v.extra, v.ss_key, nullptr, 0);
  jwCh(w, '}');
}

void jwFilament(Jw* w, const LsFilamentRec& f, const LsVendorRec* v, const LsJsonCtx* jc) {
  bool first = true;
  jwCh(w, '{');
  jwKey(w, &first, "id"); jwU(w, f.id);
  jwKey(w, &first, "registered"); jwDate(w, f.updated_at);
  jwKey(w, &first, "name"); jwStr(w, f.name);
  jwKey(w, &first, "vendor");
  if (v) jwVendor(w, *v, jc);
  else { jwRaw(w, "{"); jwStr(w, "id"); jwCh(w, ':'); jwU(w, f.vendor_id); jwRaw(w, "}"); }
  jwKey(w, &first, "material"); jwStr(w, f.material);
  jwOptNum(w, &first, "price", (f.valid & LS_FILV_PRICE) != 0, f.price);
  jwKey(w, &first, "density"); jwF(w, f.density);
  jwKey(w, &first, "diameter"); jwF(w, f.diameter);
  jwOptNum(w, &first, "weight", (f.valid & LS_FILV_WEIGHT) != 0, f.weight);
  jwOptNum(w, &first, "spool_weight", (f.valid & LS_FILV_SPOOL_WEIGHT) != 0, f.spool_weight);
  jwOptStr(w, &first, "article_number", f.article_number);
  jwOptInt(w, &first, "settings_extruder_temp", (f.valid & LS_FILV_EXTRUDER_TEMP) != 0, f.extruder_temp);
  jwOptInt(w, &first, "settings_bed_temp", (f.valid & LS_FILV_BED_TEMP) != 0, f.bed_temp);
  jwOptColor(w, &first, "color_hex", f.color_hex);
  jwOptColorList(w, &first, "multi_color_hexes", f.multi_color_hexes);
  jwOptStr(w, &first, "multi_color_direction", f.multi_color_direction);
  jwOptStr(w, &first, "external_id", f.external_id);
  if (jc && jc->filament_comment && jc->filament_comment[0]) {
    jwKey(w, &first, "comment"); jwStr(w, jc->filament_comment);
  }
  jwKey(w, &first, "extra"); jwExtra(w, f.extra, f.ss_key, nullptr, 0);
  jwKey(w, &first, "tags"); jwTagList(w, jc ? jc->store : nullptr, LS_TYPE_FILAMENT, f.id);
  jwCh(w, '}');
}

static void jwLengths(Jw* w, const LsSpoolRec& s, const LsFilamentRec* f, bool* first) {
  float used_m = 0.0f, rem_m = 0.0f;
  if (!lsSpoolUsedLength(s, f, &used_m, &rem_m)) return;
  jwKey(w, first, "used_length"); jwF(w, used_m);
  jwKey(w, first, "remaining_length"); jwF(w, rem_m);
}

void jwSpool(Jw* w, const LsSpoolRec& s, const LsFilamentRec* f, const LsVendorRec* v,
             const LsJsonCtx* jc) {
  LsJsonCtx fctx = {};
  if (jc) fctx = *jc;
  bool first = true;
  jwCh(w, '{');
  jwKey(w, &first, "id"); jwU(w, s.id);
  jwKey(w, &first, "registered"); jwDate(w, s.registered ? s.registered : s.updated_at);
  jwKey(w, &first, "filament");
  if (f) jwFilament(w, *f, v, &fctx);
  else { jwRaw(w, "{"); jwStr(w, "id"); jwCh(w, ':'); jwU(w, s.filament_id); jwRaw(w, "}"); }
  jwOptNum(w, &first, "price", (s.valid & LS_SPV_PRICE) != 0, s.price);
  const float used = (s.valid & LS_SPV_USED) ? s.used_weight : 0.0f;
  jwKey(w, &first, "used_weight"); jwF(w, used);
  if (s.valid & LS_SPV_INITIAL) {
    jwKey(w, &first, "remaining_weight"); jwF(w, lsSpoolRemainingWeight(s));
    jwKey(w, &first, "initial_weight"); jwF(w, s.initial_weight);
  }
  jwOptNum(w, &first, "spool_weight", (s.valid & LS_SPV_SPOOL_WEIGHT) != 0, s.spool_weight);
  jwLengths(w, s, f, &first);
  jwOptStr(w, &first, "location", s.location);
  jwOptStr(w, &first, "lot_nr", s.lot_nr);
  if (jc && jc->spool_comment && jc->spool_comment[0]) {
    jwKey(w, &first, "comment"); jwStr(w, jc->spool_comment);
  }
  jwKey(w, &first, "archived"); jwRaw(w, s.archived ? "true" : "false");
  if (s.last_used) { jwKey(w, &first, "last_used"); jwDate(w, s.last_used); }
  if (s.first_used) { jwKey(w, &first, "first_used"); jwDate(w, s.first_used); }
  jwKey(w, &first, "extra"); jwExtra(w, s.extra, s.ss_key, s.old_ids, s.old_id_count);
  jwKey(w, &first, "tags"); jwTagList(w, jc ? jc->store : nullptr, LS_TYPE_SPOOL, s.id);
  if (jc && jc->base_url && jc->base_url[0]) {
    char url[160];
    snprintf(url, sizeof(url), "%s/s/%s", jc->base_url, s.ss_key);
    jwKey(w, &first, "url"); jwStr(w, url);
  }
  jwCh(w, '}');
}

static const char* entityName(uint8_t t) {
  return t == LS_TYPE_FILAMENT ? "filament" : t == LS_TYPE_VENDOR ? "vendor" : "spool";
}

void jwFieldDef(Jw* w, const LsFieldDef& fd) {
  jwCh(w, '{');
  jwStr(w, "id"); jwCh(w, ':'); jwU(w, fd.id); jwCh(w, ',');
  jwStr(w, "key"); jwCh(w, ':'); jwStr(w, fd.key); jwCh(w, ',');
  jwStr(w, "name"); jwCh(w, ':'); jwStr(w, fd.name); jwCh(w, ',');
  jwStr(w, "field_type"); jwCh(w, ':'); jwStr(w, lsFieldTypeName(fd.field_type)); jwCh(w, ',');
  jwStr(w, "default_value"); jwCh(w, ':'); jwStr(w, fd.default_value); jwCh(w, ',');
  jwStr(w, "choices"); jwCh(w, ':'); jwCh(w, '[');
  if (fd.choices[0]) {
    const char* p = fd.choices;
    bool first = true;
    while (*p) {
      const char* comma = strchr(p, ',');
      const size_t n = comma ? (size_t)(comma - p) : strlen(p);
      if (!first) jwCh(w, ',');
      first = false;
      char item[LS_FIELDDEF_CHOICES_MAX];
      const size_t c = n < sizeof(item) - 1 ? n : sizeof(item) - 1;
      memcpy(item, p, c); item[c] = '\0';
      jwStr(w, item);
      if (!comma) break;
      p = comma + 1;
    }
  }
  jwCh(w, ']'); jwCh(w, ',');
  jwStr(w, "multi_choice"); jwCh(w, ':'); jwRaw(w, fd.multi_choice ? "true" : "false"); jwCh(w, ',');
  jwStr(w, "unit"); jwCh(w, ':');
  if (fd.unit[0]) jwStr(w, fd.unit); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "order"); jwCh(w, ':'); jwI(w, fd.order); jwCh(w, ',');
  jwStr(w, "entity_type"); jwCh(w, ':'); jwStr(w, entityName(fd.entity_type ? fd.entity_type : fd.target)); jwCh(w, ',');
  jwStr(w, "target"); jwCh(w, ':'); jwStr(w, entityName(fd.target));
  jwCh(w, '}');
}
