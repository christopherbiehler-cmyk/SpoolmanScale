#include "services/local_import.h"

#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

struct PSRamAlloc : ArduinoJson::Allocator {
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
static PSRamAlloc s_alloc;

static void fail(char* err, size_t n, const char* field, int entry) {
  if (err && n) snprintf(err, n, "%s: entry %d", field, entry + 1);
}

// "YYYY-MM-DDTHH:MM:SSZ" -> epoch seconds (0 for empty or bad).
static uint32_t parseTime(const char* s) {
  if (!s || !s[0]) return 0;
  int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
  if (sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return 0;
  if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return 0;
  // Days since 1970-01-01 (Howard Hinnant's civil algorithm).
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

static void readExtra(LsExtra* ex, JsonObjectConst j, const char* own_key) {
  lsExtraClear(ex);
  for (JsonPairConst kv : j) {
    const char* k = kv.key().c_str();
    if (!strcmp(k, "ss_key") || !strcmp(k, "ss_old_ids")) continue;
    if (strlen(k) > LS_EXTRA_KEY_MAX) continue;
    if (kv.value().is<const char*>()) lsExtraSet(ex, k, kv.value().as<const char*>());
  }
  (void)own_key;
}

LsStatus localImportFromJson(const LsImportIn& in, LsStore** out_store) {
  const char* json = in.json;
  const size_t len = in.len;
  LsStorage* dev = in.dev;
  char* err = in.err;
  const size_t err_size = in.err_size;
  if (!json || !out_store) return LS_ERR_BAD_ARG;
  *out_store = nullptr;
  if (err && err_size) err[0] = '\0';
  // Only the fields the import reads are kept: 400 active plus 2000 archived
  // spools fit the PSRAM much better with the rest dropped at parse time.
  JsonDocument filter;
  filter["format_version"] = true;
  filter["inventory_id"] = true;
  {
    JsonObject o = filter["vendors"].to<JsonArray>().add<JsonObject>();
    o["id"] = true; o["name"] = true; o["empty_spool_weight"] = true; o["extra"] = true;
  }
  {
    JsonObject o = filter["filaments"].to<JsonArray>().add<JsonObject>();
    for (const char* k : { "id", "name", "material", "density", "diameter", "price",
                           "weight", "spool_weight", "settings_extruder_temp", "settings_bed_temp",
                           "color_hex", "multi_color_hexes", "multi_color_direction",
                           "article_number", "external_id", "extra" }) o[k] = true;
    o["vendor"]["id"] = true;
  }
  auto spoolFilter = [](JsonObject o, bool archive) {
    for (const char* k : { "id", "remaining_weight", "initial_weight", "spool_weight",
                           "registered", "first_used", "last_used", "archived", "location",
                           "lot_nr", "extra", "tags" }) o[k] = true;
    o["tags"][0]["uid"] = true;
    o["tags"][0]["format"] = true;
    o["filament"]["id"] = true;
    if (archive) {
      o["filament"]["name"] = true;
      o["filament"]["material"] = true;
      o["filament"]["density"] = true;
      o["filament"]["diameter"] = true;
      o["filament"]["weight"] = true;
      o["filament"]["spool_weight"] = true;
      o["filament"]["article_number"] = true;
      o["filament"]["external_id"] = true;
      o["filament"]["color_hex"] = true;
      o["filament"]["multi_color_hexes"] = true;
      o["filament"]["multi_color_direction"] = true;
      o["filament"]["extra"] = true;
      o["filament"]["vendor"]["id"] = true;
      o["filament"]["vendor"]["name"] = true;
      o["filament"]["vendor"]["empty_spool_weight"] = true;
      o["filament"]["vendor"]["extra"] = true;
    }
  };
  spoolFilter(filter["spools"].to<JsonArray>().add<JsonObject>(), false);
  {
    JsonObject o = filter["archive"].to<JsonArray>().add<JsonObject>();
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
  {
    JsonObject o = filter["field_definitions"].to<JsonArray>().add<JsonObject>();
    for (const char* k : { "id", "target", "key", "name", "field_type", "default_value" }) o[k] = true;
  }
  JsonDocument doc(&s_alloc);
  if (deserializeJson(doc, json, len, DeserializationOption::Filter(filter)) != DeserializationError::Ok) {
    if (err && err_size) snprintf(err, err_size, "json");
    return LS_ERR_CORRUPT;
  }
  if ((doc["format_version"] | 0) != (int)LS_FORMAT_VERSION) {
    if (err && err_size) snprintf(err, err_size, "format_version");
    return LS_ERR_BAD_ARG;
  }
  const char* inv = doc["inventory_id"] | "";
  if (strlen(inv) != LS_INV_ID_CHARS) {
    if (err && err_size) snprintf(err, err_size, "inventory_id");
    return LS_ERR_BAD_ARG;
  }
  JsonArrayConst vendors = doc["vendors"].as<JsonArrayConst>();
  JsonArrayConst filaments = doc["filaments"].as<JsonArrayConst>();
  JsonArrayConst spools = doc["spools"].as<JsonArrayConst>();
  JsonArrayConst fields = doc["field_definitions"].as<JsonArrayConst>();
  if (vendors.isNull() || filaments.isNull() || spools.isNull()) {
    if (err && err_size) snprintf(err, err_size, "lists");
    return LS_ERR_BAD_ARG;
  }
  if (vendors.size() > LS_MAX_VENDORS || filaments.size() > LS_MAX_FILAMENTS ||
      spools.size() > LS_MAX_ACTIVE_SPOOLS || fields.size() > LS_MAX_FIELD_DEFS) {
    if (err && err_size) snprintf(err, err_size, "limit");
    return LS_ERR_LIMIT;
  }
  LsStore* st = (LsStore*)heap_caps_malloc(sizeof(LsStore), MALLOC_CAP_SPIRAM);
  if (!st) st = (LsStore*)malloc(sizeof(LsStore));
  if (!st) {
    if (err && err_size) snprintf(err, err_size, "LS-14");
    return LS_ERR_FULL;
  }
  memset(st, 0, sizeof(LsStore));
  lsStoreInit(st, inv, 0);

  int i = 0;
  for (JsonObjectConst vj : vendors) {
    LsVendorRec v = {};
    v.id = (uint32_t)(vj["id"] | 0);
    if (!v.id) { fail(err, err_size, "vendor.id", i); heap_caps_free(st); return LS_ERR_BAD_ARG; }
    const char* key = vj["extra"]["ss_key"] | vj["ss_key"] | "";
    if (key[0]) snprintf(v.ss_key, sizeof(v.ss_key), "%s", key);
    else makeKey(vj["name"] | "", v.id * 31u + 7u, v.ss_key);
    snprintf(v.name, sizeof(v.name), "%s", vj["name"] | "");
    if (vj["empty_spool_weight"].is<float>()) {
      v.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT;
      v.empty_spool_weight = vj["empty_spool_weight"] | 0.0f;
    }
    if (vj["extra"].is<JsonObjectConst>()) readExtra(&v.extra, vj["extra"].as<JsonObjectConst>(), v.ss_key);
    if (lsStoreAddVendor(st, v) != LS_OK) { fail(err, err_size, "vendor", i); heap_caps_free(st); return LS_ERR_LIMIT; }
    i++;
  }
  i = 0;
  for (JsonObjectConst fj : filaments) {
    LsFilamentRec f = {};
    f.id = (uint32_t)(fj["id"] | 0);
    if (!f.id) { fail(err, err_size, "filament.id", i); heap_caps_free(st); return LS_ERR_BAD_ARG; }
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
    if (fj["extra"].is<JsonObjectConst>()) readExtra(&f.extra, fj["extra"].as<JsonObjectConst>(), f.ss_key);
    if (lsStoreAddFilament(st, f) != LS_OK) { fail(err, err_size, "filament", i); heap_caps_free(st); return LS_ERR_LIMIT; }
    i++;
  }
  i = 0;
  for (JsonObjectConst sj : spools) {
    LsSpoolRec s = {};
    s.id = (uint32_t)(sj["id"] | 0);
    if (!s.id) { fail(err, err_size, "spool.id", i); heap_caps_free(st); return LS_ERR_BAD_ARG; }
    const char* key = sj["extra"]["ss_key"] | "";
    if (key[0]) snprintf(s.ss_key, sizeof(s.ss_key), "%s", key);
    else makeKey(sj["id"] | "", s.id * 41u + 13u, s.ss_key);
    const uint32_t fil_id = (uint32_t)(sj["filament"]["id"] | 0);
    if (fil_id) { s.filament_id = fil_id; s.valid |= LS_SPV_FILAMENT; }
    if (sj["remaining_weight"].is<float>()) { s.valid |= LS_SPV_REMAINING; s.remaining_weight = sj["remaining_weight"] | 0.0f; }
    if (sj["initial_weight"].is<float>()) { s.valid |= LS_SPV_INITIAL; s.initial_weight = sj["initial_weight"] | 0.0f; }
    if (sj["spool_weight"].is<float>()) { s.valid |= LS_SPV_SPOOL_WEIGHT; s.spool_weight = sj["spool_weight"] | 0.0f; }
    s.registered = parseTime(sj["registered"] | "");
    if (s.registered) s.valid |= LS_SPV_REGISTERED;
    s.first_used = parseTime(sj["first_used"] | "");
    if (s.first_used) s.valid |= LS_SPV_FIRST_USED;
    s.last_used = parseTime(sj["last_used"] | "");
    if (s.last_used) s.valid |= LS_SPV_LAST_USED;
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
    if (sj["extra"].is<JsonObjectConst>()) readExtra(&s.extra, sj["extra"].as<JsonObjectConst>(), s.ss_key);
    if (lsStoreAddSpool(st, s) != LS_OK) { fail(err, err_size, "spool", i); heap_caps_free(st); return LS_ERR_LIMIT; }
    i++;
  }
  i = 0;
  for (JsonObjectConst dj : fields) {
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
    if (!fd.key[0]) { fail(err, err_size, "field.key", i); heap_caps_free(st); return LS_ERR_BAD_ARG; }
    if (lsStoreAddFieldDef(st, fd) != LS_OK) { fail(err, err_size, "field", i); heap_caps_free(st); return LS_ERR_LIMIT; }
    i++;
  }
  // Archived spools: written into the archive file and index (up to 2000).
  // A new import replaces the archive too: a backup without archive is empty.
  JsonArrayConst archive = doc["archive"].as<JsonArrayConst>();
  if (dev && !archive.isNull()) {
    // First pass: ids and keys present, well formed and unique. All LS-13
    // cases are decided here, before the archive file is touched.
    const uint32_t n = archive.size();
    const uint32_t cap = n ? n : 1u;
    uint32_t* ids = (uint32_t*)heap_caps_malloc(cap * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    char (*keys)[LS_KEY_CHARS + 1] =
        (char (*)[LS_KEY_CHARS + 1])heap_caps_malloc(cap * (LS_KEY_CHARS + 1), MALLOC_CAP_SPIRAM);
    if (!ids || !keys) {
      heap_caps_free(ids); heap_caps_free(keys);
      if (err && err_size) snprintf(err, err_size, "LS-14");
      heap_caps_free(st);
      return LS_ERR_FULL;
    }
    int ai = 0;
    for (JsonObjectConst sj : archive) {
      const uint32_t id = (uint32_t)(sj["id"] | 0);
      if (!id) { fail(err, err_size, "archive.id", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_BAD_ARG; }
      const char* k = sj["extra"]["ss_key"] | "";
      char key[LS_KEY_CHARS + 1] = "";
      if (k[0]) {
        if (strlen(k) != LS_KEY_CHARS) { fail(err, err_size, "archive.ss_key", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_BAD_ARG; }
        snprintf(key, sizeof(key), "%s", k);
      }
      for (int j = 0; j < ai; j++) {
        if (ids[j] == id) { fail(err, err_size, "archive.id", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_DUPLICATE; }
        if (key[0] && strncmp(keys[j], key, LS_KEY_CHARS) == 0) { fail(err, err_size, "archive", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_DUPLICATE; }
      }
      ids[ai] = id;
      memcpy(keys[ai], key, LS_KEY_CHARS);
      keys[ai][LS_KEY_CHARS] = '\0';
      ai++;
    }
    heap_caps_free(ids);
    heap_caps_free(keys);
  }
  if (dev) {
    if (!archive.isNull() && archive.size() > LS_MAX_ARCHIVE_SPOOLS) {
      if (err && err_size) snprintf(err, err_size, "archive");
      heap_caps_free(st);
      return LS_ERR_ARCHIVE_FULL;
    }
    if (lsStorageArchiveReset(dev) != LS_OK) {
      if (err && err_size) snprintf(err, err_size, "archive reset");
      heap_caps_free(st);
      return LS_ERR_IO;
    }
  }
  if (!archive.isNull()) {
    int ai = 0;
    for (JsonObjectConst sj : archive) {
      LsSpoolRec s = {};
      LsFilamentRec fil = {};
      LsVendorRec ven = {};
      s.id = (uint32_t)(sj["id"] | 0);
      if (!s.id) { fail(err, err_size, "archive.id", ai); heap_caps_free(st); return LS_ERR_BAD_ARG; }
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
      const LsStatus ast = lsStorageArchiveBatchAdd(dev, s, fil, ven);
      if (ast == LS_ERR_ARCHIVE_FULL) {
        if (err && err_size) snprintf(err, err_size, "archive.%d: full", ai + 1);
        heap_caps_free(st);
        return LS_ERR_ARCHIVE_FULL;
      }
      if (ast != LS_OK) {
        fail(err, err_size, "archive", ai);
        heap_caps_free(st);
        return ast;
      }
      ai++;
    }
    // One index write for the whole batch: the record file and the index file
    // are each opened once instead of once per entry (N-32).
    const LsStatus cst = lsStorageArchiveBatchCommit(dev);
    if (cst != LS_OK) {
      if (err && err_size) snprintf(err, err_size, "archive commit");
      heap_caps_free(st);
      return cst;
    }
  }
  *out_store = st;
  return LS_OK;
}
