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

// ISO 8601 UTC "YYYY-MM-DDTHH:MM:SSZ" from epoch seconds; 0 -> empty string.
static void isoTime(uint32_t epoch, char out[24]) {
  out[0] = '\0';
  if (epoch == 0) return;
  const uint32_t days = epoch / 86400u;
  const uint32_t sec = epoch % 86400u;
  // days since 1970-01-01 to year/month/day (Howard Hinnant's civil algorithm).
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

// ------------------------------------------------------------
//  Extra fields as a JSON object (values are raw strings)
// ------------------------------------------------------------

static void jwExtra(Jw* w, const LsExtra& e, const char* ss_key, const uint32_t* old_ids, uint8_t old_count) {
  jwCh(w, '{');
  bool first = true;
  if (ss_key && ss_key[0]) {
    jwStr(w, "ss_key");
    jwCh(w, ':');
    jwStr(w, ss_key);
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
    jwStr(w, "ss_old_ids");
    jwCh(w, ':');
    jwStr(w, list);
    first = false;
  }
  struct Cur { const uint8_t* d; size_t len; size_t pos; const uint8_t* k; size_t klen; const uint8_t* v; size_t vlen; } c =
      { e.data, e.len, 0, nullptr, 0, nullptr, 0 };
  auto next = [](Cur& c) -> bool {
    if (c.pos >= c.len) return false;
    size_t p = c.pos;
    size_t kl = c.d[p++];
    if (p + kl + 2 > c.len) return false;
    const uint8_t* kp = c.d + p;
    p += kl;
    size_t vl = (size_t)c.d[p] | ((size_t)c.d[p + 1] << 8);
    p += 2;
    if (p + vl > c.len) return false;
    c.k = kp; c.klen = kl; c.v = c.d + p; c.vlen = vl; c.pos = p + vl;
    return true;
  };
  while (next(c)) {
    char key[LS_EXTRA_KEY_MAX + 1u];
    char val[LS_EXTRA_VALUE_MAX + 1u];
    const size_t kn = c.klen > LS_EXTRA_KEY_MAX ? LS_EXTRA_KEY_MAX : c.klen;
    const size_t vn = c.vlen > LS_EXTRA_VALUE_MAX ? LS_EXTRA_VALUE_MAX : c.vlen;
    memcpy(key, c.k, kn);
    key[kn] = '\0';
    memcpy(val, c.v, vn);
    val[vn] = '\0';
    if (!first) jwCh(w, ',');
    jwStr(w, key);
    jwCh(w, ':');
    jwStr(w, val);
    first = false;
  }
  jwCh(w, '}');
}

// ------------------------------------------------------------
//  Records to JSON
// ------------------------------------------------------------

void jwVendor(Jw* w, const LsVendorRec& v) {
  jwCh(w, '{');
  jwStr(w, "id"); jwCh(w, ':'); jwU(w, v.id); jwCh(w, ',');
  jwStr(w, "registered"); jwCh(w, ':'); jwDate(w, v.updated_at); jwCh(w, ',');
  jwStr(w, "name"); jwCh(w, ':'); jwStr(w, v.name); jwCh(w, ',');
  jwStr(w, "empty_spool_weight"); jwCh(w, ':');
  if (v.valid & LS_VENV_EMPTY_SPOOL_WEIGHT) jwF(w, v.empty_spool_weight); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "extra"); jwCh(w, ':'); jwExtra(w, v.extra, v.ss_key, nullptr, 0);
  jwCh(w, '}');
}

void jwFilament(Jw* w, const LsFilamentRec& f, const LsVendorRec* v) {
  jwCh(w, '{');
  jwStr(w, "id"); jwCh(w, ':'); jwU(w, f.id); jwCh(w, ',');
  jwStr(w, "registered"); jwCh(w, ':'); jwDate(w, f.updated_at); jwCh(w, ',');
  jwStr(w, "name"); jwCh(w, ':'); jwStr(w, f.name); jwCh(w, ',');
  jwStr(w, "vendor"); jwCh(w, ':');
  if (v) jwVendor(w, *v);
  else { jwRaw(w, "{"); jwStr(w, "id"); jwCh(w, ':'); jwU(w, f.vendor_id); jwRaw(w, "}"); }
  jwCh(w, ',');
  jwStr(w, "material"); jwCh(w, ':'); jwStr(w, f.material); jwCh(w, ',');
  jwStr(w, "price"); jwCh(w, ':');
  if (f.valid & LS_FILV_PRICE) jwF(w, f.price); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "density"); jwCh(w, ':'); jwF(w, f.density); jwCh(w, ',');
  jwStr(w, "diameter"); jwCh(w, ':'); jwF(w, f.diameter); jwCh(w, ',');
  jwStr(w, "weight"); jwCh(w, ':');
  if (f.valid & LS_FILV_WEIGHT) jwF(w, f.weight); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "spool_weight"); jwCh(w, ':');
  if (f.valid & LS_FILV_SPOOL_WEIGHT) jwF(w, f.spool_weight); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "article_number"); jwCh(w, ':'); jwStr(w, f.article_number); jwCh(w, ',');
  jwStr(w, "settings_extruder_temp"); jwCh(w, ':');
  if (f.valid & LS_FILV_EXTRUDER_TEMP) jwI(w, f.extruder_temp); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "settings_bed_temp"); jwCh(w, ':');
  if (f.valid & LS_FILV_BED_TEMP) jwI(w, f.bed_temp); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "color_hex"); jwCh(w, ':');
  if (f.color_hex[0]) jwStr(w, f.color_hex); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "multi_color_hexes"); jwCh(w, ':'); jwStr(w, f.multi_color_hexes); jwCh(w, ',');
  jwStr(w, "multi_color_direction"); jwCh(w, ':'); jwStr(w, f.multi_color_direction); jwCh(w, ',');
  jwStr(w, "external_id"); jwCh(w, ':'); jwStr(w, f.external_id); jwCh(w, ',');
  jwStr(w, "extra"); jwCh(w, ':'); jwExtra(w, f.extra, f.ss_key, nullptr, 0);
  jwCh(w, '}');
}

void jwSpool(Jw* w, const LsSpoolRec& s, const LsFilamentRec* f, const LsVendorRec* v,
             const char* base_url) {
  jwCh(w, '{');
  jwStr(w, "id"); jwCh(w, ':'); jwU(w, s.id); jwCh(w, ',');
  jwStr(w, "registered"); jwCh(w, ':'); jwDate(w, s.registered ? s.registered : s.updated_at); jwCh(w, ',');
  jwStr(w, "filament"); jwCh(w, ':');
  if (f) jwFilament(w, *f, v);
  else { jwRaw(w, "{"); jwStr(w, "id"); jwCh(w, ':'); jwU(w, s.filament_id); jwRaw(w, "}"); }
  jwCh(w, ',');
  jwStr(w, "remaining_weight"); jwCh(w, ':');
  if (s.valid & LS_SPV_REMAINING) jwF(w, s.remaining_weight); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "initial_weight"); jwCh(w, ':');
  if (s.valid & LS_SPV_INITIAL) jwF(w, s.initial_weight); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "spool_weight"); jwCh(w, ':');
  if (s.valid & LS_SPV_SPOOL_WEIGHT) jwF(w, s.spool_weight); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "used_weight"); jwCh(w, ':');
  if ((s.valid & LS_SPV_INITIAL) && (s.valid & LS_SPV_REMAINING)) jwF(w, s.initial_weight - s.remaining_weight);
  else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "location"); jwCh(w, ':');
  if (s.location[0]) jwStr(w, s.location); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "lot_nr"); jwCh(w, ':');
  if (s.lot_nr[0]) jwStr(w, s.lot_nr); else jwRaw(w, "null");
  jwCh(w, ',');
  jwStr(w, "archived"); jwCh(w, ':'); jwRaw(w, s.archived ? "true" : "false"); jwCh(w, ',');
  jwStr(w, "last_used"); jwCh(w, ':'); jwDate(w, s.last_used); jwCh(w, ',');
  jwStr(w, "first_used"); jwCh(w, ':'); jwDate(w, s.first_used); jwCh(w, ',');
  jwStr(w, "extra"); jwCh(w, ':'); jwExtra(w, s.extra, s.ss_key, s.old_ids, s.old_id_count); jwCh(w, ',');
  jwStr(w, "tags"); jwCh(w, ':');
  jwCh(w, '[');
  for (uint8_t i = 0; i < s.tag_count && i < LS_MAX_TAGS_PER_SPOOL; i++) {
    if (i) jwCh(w, ',');
    jwCh(w, '{');
    jwStr(w, "uid"); jwCh(w, ':'); jwStr(w, s.tags[i].uid); jwCh(w, ',');
    jwStr(w, "format"); jwCh(w, ':');
    jwStr(w, s.tags[i].format == LS_TAGFMT_BAMBU ? "bambu" : "ntag");
    jwCh(w, '}');
  }
  jwCh(w, ']');
  if (base_url && base_url[0]) {
    char url[160];
    snprintf(url, sizeof(url), "%s/s/%s", base_url, s.ss_key);
    jwCh(w, ',');
    jwStr(w, "url"); jwCh(w, ':'); jwStr(w, url);
  }
  jwCh(w, '}');
}

