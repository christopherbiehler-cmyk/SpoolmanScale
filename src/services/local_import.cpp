#include "services/local_import.h"

#include <ArduinoJson.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "services/local_spoolman_json.h"
#include "local_import_common.inc"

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

static uint32_t nowOrZero() {
  const time_t t = time(nullptr);
  return t > 1000000000 ? (uint32_t)t : 0;
}

static void fail(char* err, size_t n, const char* field, int entry) {
  if (err && n) snprintf(err, n, "%s: entry %d", field, entry + 1);
}

struct ImpCold {
  LsStorage* dev;
  LsStore* st;
  uint8_t type;
  uint32_t id;
  const void* rec;
  const char* comment;
  const char* field;
  int i;
  char* err;
  size_t en;
};

static bool writeImportedCold(const ImpCold& c) {
  if (!c.dev) return true;
  if (!lsCommentValid(c.comment)) { fail(c.err, c.en, c.field, c.i); return false; }
  int slot = -1;
  if (c.type == LS_TYPE_VENDOR) slot = lsStoreFindVendorById(c.st, c.id);
  else if (c.type == LS_TYPE_FILAMENT) slot = lsStoreFindFilamentById(c.st, c.id);
  else if (c.type == LS_TYPE_SPOOL) slot = lsStoreFindSpoolById(c.st, c.id);
  if (slot < 0) return true;
  if (lsStorageColdWrite(c.dev, c.type, (uint32_t)slot, c.rec) != LS_OK ||
      lsStorageCommentWriteFor(c.dev, c.type, (uint32_t)slot, c.comment) != LS_OK) {
    fail(c.err, c.en, c.field, c.i);
    return false;
  }
  return true;
}

struct ImpCtx {
  LsStorage* dev;
  char* err;
  size_t en;
};

static bool addVendor(LsStore* st, const ImpCtx& c, JsonObjectConst vj, int i) {
  LsStorage* dev = c.dev; char* err = c.err; size_t err_size = c.en;
  LsVendorRec v = {};
  v.id = (uint32_t)(vj["id"] | 0);
  if (!v.id) { fail(err, err_size, "vendor.id", i); return false; }
  char kbuf[LS_KEY_CHARS + 1] = "";
  impUnquote(vj["extra"]["ss_key"] | vj["ss_key"] | "", kbuf, sizeof(kbuf));
  if (kbuf[0]) snprintf(v.ss_key, sizeof(v.ss_key), "%s", kbuf);
  else impMakeKey(vj["name"] | "", v.id * 31u + 7u, v.ss_key);
  snprintf(v.name, sizeof(v.name), "%s", vj["name"] | "");
  impReadColdVendor(&v, vj);
  if (vj["empty_spool_weight"].is<float>()) {
    v.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT;
    v.empty_spool_weight = vj["empty_spool_weight"] | 0.0f;
  }
  if (lsStoreAddVendor(st, v) != LS_OK) { fail(err, err_size, "vendor", i); return false; }
  ImpCold wc = { dev, st, LS_TYPE_VENDOR, v.id, &v, vj["comment"] | "", "vendor", i, err, err_size };
  return writeImportedCold(wc);
}

static bool addFilament(LsStore* st, const ImpCtx& c, JsonObjectConst fj, int i) {
  LsStorage* dev = c.dev; char* err = c.err; size_t err_size = c.en;
  LsFilamentRec f = {};
  f.id = (uint32_t)(fj["id"] | 0);
  if (!f.id) { fail(err, err_size, "filament.id", i); return false; }
  char kbuf[LS_KEY_CHARS + 1] = "";
  impUnquote(fj["extra"]["ss_key"] | "", kbuf, sizeof(kbuf));
  if (kbuf[0]) snprintf(f.ss_key, sizeof(f.ss_key), "%s", kbuf);
  else impMakeKey(fj["name"] | "", f.id * 37u + 11u, f.ss_key);
  f.vendor_id = (uint32_t)(fj["vendor"]["id"] | 0);
  snprintf(f.name, sizeof(f.name), "%s", fj["name"] | "");
  snprintf(f.material, sizeof(f.material), "%s", fj["material"] | "");
  impNormColor(fj["color_hex"] | "", f.color_hex, sizeof(f.color_hex));
  snprintf(f.multi_color_direction, sizeof(f.multi_color_direction), "%s", fj["multi_color_direction"] | "");
  f.density = fj["density"] | 0.0f;
  f.diameter = fj["diameter"] | 1.75f;
  if (fj["weight"].is<float>()) { f.valid |= LS_FILV_WEIGHT; f.weight = fj["weight"] | 0.0f; }
  if (fj["spool_weight"].is<float>()) { f.valid |= LS_FILV_SPOOL_WEIGHT; f.spool_weight = fj["spool_weight"] | 0.0f; }
  if (fj["settings_extruder_temp"].is<int>()) { f.valid |= LS_FILV_EXTRUDER_TEMP; f.extruder_temp = (int16_t)(fj["settings_extruder_temp"] | 0); }
  if (fj["settings_bed_temp"].is<int>()) { f.valid |= LS_FILV_BED_TEMP; f.bed_temp = (int16_t)(fj["settings_bed_temp"] | 0); }
  impReadExtraAndColdFilament(&f, fj);
  if (lsStoreAddFilament(st, f) != LS_OK) { fail(err, err_size, "filament", i); return false; }
  impReadTags(st, LS_TYPE_FILAMENT, f.id, fj["tags"].as<JsonArrayConst>());
  ImpCold wc = { dev, st, LS_TYPE_FILAMENT, f.id, &f, fj["comment"] | "", "filament", i, err, err_size };
  return writeImportedCold(wc);
}

static void readSpoolCommon(LsSpoolRec* s, LsStore* st, JsonObjectConst sj) {
  s->registered = impParseTime(sj["registered"] | "");
  if (s->registered) s->valid |= LS_SPV_REGISTERED;
  else if (nowOrZero() > 0) { s->registered = nowOrZero(); s->valid |= LS_SPV_REGISTERED; }
  s->first_used = impParseTime(sj["first_used"] | "");
  if (s->first_used) s->valid |= LS_SPV_FIRST_USED;
  s->last_used = impParseTime(sj["last_used"] | "");
  if (s->last_used) s->valid |= LS_SPV_LAST_USED;
  snprintf(s->location, sizeof(s->location), "%s", sj["location"] | "");
  impReadColdSpool(s, sj, false);
  impReadTags(st, LS_TYPE_SPOOL, s->id, sj["tags"].as<JsonArrayConst>());
}

static bool addSpool(LsStore* st, const ImpCtx& c, JsonObjectConst sj, int i) {
  LsStorage* dev = c.dev; char* err = c.err; size_t err_size = c.en;
  LsSpoolRec s = {};
  s.id = (uint32_t)(sj["id"] | 0);
  if (!s.id) { fail(err, err_size, "spool.id", i); return false; }
  char kbuf[LS_KEY_CHARS + 1] = "";
  impUnquote(sj["extra"]["ss_key"] | "", kbuf, sizeof(kbuf));
  if (kbuf[0]) snprintf(s.ss_key, sizeof(s.ss_key), "%s", kbuf);
  else impMakeKey(sj["id"] | "", s.id * 41u + 13u, s.ss_key);
  const uint32_t fil_id = (uint32_t)(sj["filament"]["id"] | 0);
  if (fil_id) { s.filament_id = fil_id; s.valid |= LS_SPV_FILAMENT; }
  impReadSpoolWeights(&s, sj);
  s.archived = (sj["archived"] | false) ? 1 : 0;
  readSpoolCommon(&s, st, sj);
  if (lsStoreAddSpool(st, s) != LS_OK) { fail(err, err_size, "spool", i); return false; }
  ImpCold wc = { dev, st, LS_TYPE_SPOOL, s.id, &s, sj["comment"] | "", "spool", i, err, err_size };
  return writeImportedCold(wc);
}

static bool addField(LsStore* st, JsonObjectConst dj, int i, const ImpCtx& c) {
  char* err = c.err; size_t err_size = c.en;
  LsFieldDef fd = {};
  impReadFieldDef(&fd, dj, i);
  if (!fd.key[0]) { fail(err, err_size, "field.key", i); return false; }
  if (lsStoreAddFieldDef(st, fd) != LS_OK) { fail(err, err_size, "field", i); return false; }
  return true;
}

static void archiveRecordFromJson(JsonObjectConst sj, LsSpoolRec& s, LsFilamentRec& fil,
                                  LsVendorRec& ven) {
  s.id = (uint32_t)(sj["id"] | 0);
  char kbuf[LS_KEY_CHARS + 1] = "";
  impUnquote(sj["extra"]["ss_key"] | "", kbuf, sizeof(kbuf));
  if (kbuf[0]) snprintf(s.ss_key, sizeof(s.ss_key), "%s", kbuf);
  else impMakeKey(sj["id"] | "", s.id * 43u + 17u, s.ss_key);
  JsonObjectConst fj = sj["filament"].as<JsonObjectConst>();
  fil.id = (uint32_t)(fj["id"] | 0);
  if (fil.id) {
    char fk[LS_KEY_CHARS + 1] = "";
    impUnquote(fj["extra"]["ss_key"] | "", fk, sizeof(fk));
    if (fk[0]) snprintf(fil.ss_key, sizeof(fil.ss_key), "%s", fk);
    else impMakeKey(fj["name"] | "", fil.id * 47u + 19u, fil.ss_key);
    snprintf(fil.name, sizeof(fil.name), "%s", fj["name"] | "");
    snprintf(fil.material, sizeof(fil.material), "%s", fj["material"] | "");
    impNormColor(fj["color_hex"] | "", fil.color_hex, sizeof(fil.color_hex));
    snprintf(fil.multi_color_direction, sizeof(fil.multi_color_direction), "%s", fj["multi_color_direction"] | "");
    fil.density = fj["density"] | 0.0f;
    fil.diameter = fj["diameter"] | 1.75f;
    if (fj["weight"].is<float>()) { fil.valid |= LS_FILV_WEIGHT; fil.weight = fj["weight"] | 0.0f; }
    if (fj["spool_weight"].is<float>()) { fil.valid |= LS_FILV_SPOOL_WEIGHT; fil.spool_weight = fj["spool_weight"] | 0.0f; }
    impReadExtraAndColdFilament(&fil, fj);
    JsonObjectConst vj = fj["vendor"].as<JsonObjectConst>();
    ven.id = (uint32_t)(vj["id"] | 0);
    if (ven.id) {
      char vk[LS_KEY_CHARS + 1] = "";
      impUnquote(vj["extra"]["ss_key"] | "", vk, sizeof(vk));
      if (vk[0]) snprintf(ven.ss_key, sizeof(ven.ss_key), "%s", vk);
      else impMakeKey(vj["name"] | "", ven.id * 53u + 23u, ven.ss_key);
      snprintf(ven.name, sizeof(ven.name), "%s", vj["name"] | "");
      impReadColdVendor(&ven, vj);
      if (vj["empty_spool_weight"].is<float>()) {
        ven.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT;
        ven.empty_spool_weight = vj["empty_spool_weight"] | 0.0f;
      }
    }
    fil.vendor_id = ven.id;
  }
  s.filament_id = fil.id;
  if (fil.id) s.valid |= LS_SPV_FILAMENT;
  impReadSpoolWeights(&s, sj);
  s.archived = 1;
  s.registered = impParseTime(sj["registered"] | ""); if (s.registered) s.valid |= LS_SPV_REGISTERED;
  s.first_used = impParseTime(sj["first_used"] | ""); if (s.first_used) s.valid |= LS_SPV_FIRST_USED;
  s.last_used = impParseTime(sj["last_used"] | ""); if (s.last_used) s.valid |= LS_SPV_LAST_USED;
  snprintf(s.location, sizeof(s.location), "%s", sj["location"] | "");
  impReadColdSpool(&s, sj, true);
}

static void buildFilters(JsonDocument& filter) {
  filter["format_version"] = true;
  filter["inventory_id"] = true;
  {
    JsonObject o = filter["vendors"].to<JsonArray>().add<JsonObject>();
    for (const char* k : { "id", "name", "comment", "empty_spool_weight", "external_id", "extra" })
      o[k] = true;
  }
  {
    JsonObject o = filter["filaments"].to<JsonArray>().add<JsonObject>();
    for (const char* k : { "id", "name", "comment", "material", "density", "diameter", "price",
                           "weight", "spool_weight", "settings_extruder_temp", "settings_bed_temp",
                           "color_hex", "multi_color_hexes", "multi_color_direction",
                           "article_number", "external_id", "extra", "tags" }) o[k] = true;
    o["vendor"]["id"] = true;
    o["tags"][0]["uid"] = true;
    o["tags"][0]["format"] = true;
    o["tags"][0]["added"] = true;
  }
  auto spoolFilter = [](JsonObject o, bool archive) {
    for (const char* k : { "id", "remaining_weight", "used_weight", "initial_weight", "spool_weight",
                           "price", "registered", "first_used", "last_used", "archived", "location",
                           "lot_nr", "comment", "extra", "tags" }) o[k] = true;
    o["tags"][0]["uid"] = true;
    o["tags"][0]["format"] = true;
    o["tags"][0]["added"] = true;
    o["filament"]["id"] = true;
    if (archive) {
      for (const char* k : { "name", "comment", "material", "density", "diameter", "price", "weight",
                             "spool_weight", "article_number", "external_id", "color_hex",
                             "multi_color_hexes", "multi_color_direction", "extra" })
        o["filament"][k] = true;
      o["filament"]["vendor"]["id"] = true;
      o["filament"]["vendor"]["name"] = true;
      o["filament"]["vendor"]["comment"] = true;
      o["filament"]["vendor"]["empty_spool_weight"] = true;
      o["filament"]["vendor"]["external_id"] = true;
      o["filament"]["vendor"]["extra"] = true;
    }
  };
  spoolFilter(filter["spools"].to<JsonArray>().add<JsonObject>(), false);
  spoolFilter(filter["archive"].to<JsonArray>().add<JsonObject>(), true);
  {
    JsonObject o = filter["field_definitions"].to<JsonArray>().add<JsonObject>();
    for (const char* k : { "id", "target", "entity_type", "key", "name", "field_type",
                           "default_value", "choices", "multi_choice", "unit", "order" }) o[k] = true;
  }
}

struct ImpArch {
  LsStore* st;
  LsStorage* dev;
  ImpCtx ctx;
};

static void importArchiveElements(JsonDocument* doc, JsonArrayConst archive,
                                  const ImpArch& a, LsStatus* out) {
  (void)doc;
  LsStore* st = a.st; LsStorage* dev = a.dev; char* err = a.ctx.err; size_t err_size = a.ctx.en;
  char* cbuf = (char*)malloc(3u * LS_COMMENT_BUF_BYTES);
  if (!cbuf) { if (err && err_size) snprintf(err, err_size, "LS-14"); *out = LS_ERR_FULL; return; }
  char* cptr[3] = { cbuf, cbuf + LS_COMMENT_BUF_BYTES, cbuf + 2u * LS_COMMENT_BUF_BYTES };
  int ai = 0;
  for (JsonObjectConst sj : archive) {
    LsSpoolRec s = {}; LsFilamentRec fil = {}; LsVendorRec ven = {};
    archiveRecordFromJson(sj, s, fil, ven);
    if (!s.id) { fail(err, err_size, "archive.id", ai); free(cbuf); *out = LS_ERR_BAD_ARG; return; }
    impReadTags(st, LS_TYPE_SPOOL, s.id, sj["tags"].as<JsonArrayConst>());
    const char* cs = sj["comment"] | "";
    const char* cf = sj["filament"]["comment"] | "";
    const char* cv = sj["filament"]["vendor"]["comment"] | "";
    if (!lsCommentValid(cs) || !lsCommentValid(cf) || !lsCommentValid(cv)) {
      fail(err, err_size, "archive.comment", ai); free(cbuf); *out = LS_ERR_COMMENT; return;
    }
    snprintf(cptr[0], LS_COMMENT_BUF_BYTES, "%s", cs);
    snprintf(cptr[1], LS_COMMENT_BUF_BYTES, "%s", cf);
    snprintf(cptr[2], LS_COMMENT_BUF_BYTES, "%s", cv);
    if (dev) {
      const char* comments[3] = { cptr[0], cptr[1], cptr[2] };
      const LsStatus ast = lsStorageArchiveBatchAddEx(dev, s, fil, ven, comments);
      if (ast == LS_ERR_ARCHIVE_FULL) {
        if (err && err_size) snprintf(err, err_size, "archive.%d: full", ai + 1);
        free(cbuf); *out = LS_ERR_ARCHIVE_FULL; return;
      }
      if (ast != LS_OK) {
        fail(err, err_size, "archive", ai); free(cbuf); *out = ast; return;
      }
    }
    ai++;
  }
  free(cbuf);
  if (dev) {
    const LsStatus cst = lsStorageArchiveBatchCommit(dev);
    if (cst != LS_OK) {
      if (err && err_size) snprintf(err, err_size, "archive commit");
      *out = cst; return;
    }
  }
  *out = LS_OK;
}

static LsStatus importBody(JsonDocument& doc, LsStorage* dev, char* err, size_t err_size,
                           LsStore** out_store) {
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
  ImpCtx ict = { dev, err, err_size };
  // Cold and comment files are staged in *.new files by the storage layer;
  // the active card files and archive index stay untouched until commit.
  int i = 0;
  for (JsonObjectConst vj : vendors) { if (!addVendor(st, ict, vj, i++)) break; }
  if (!err || !err[0]) {
    i = 0;
    for (JsonObjectConst fj : filaments) { if (!addFilament(st, ict, fj, i++)) break; }
  }
  if (!err || !err[0]) {
    i = 0;
    for (JsonObjectConst sj : spools) { if (!addSpool(st, ict, sj, i++)) break; }
  }
  if (err && err[0]) { heap_caps_free(st); return LS_ERR_BAD_ARG; }
  int fi = 0;
  for (JsonObjectConst dj : fields) {
    if (!addField(st, dj, fi++, ict)) { heap_caps_free(st); return LS_ERR_BAD_ARG; }
  }
  JsonArrayConst archive = doc["archive"].as<JsonArrayConst>();
  if (dev && !archive.isNull()) {
    const uint32_t n = archive.size();
    const uint32_t cap = n ? n : 1u;
    uint32_t* ids = (uint32_t*)heap_caps_malloc(cap * sizeof(uint32_t), MALLOC_CAP_SPIRAM);
    char (*keys)[LS_KEY_CHARS + 1] =
        (char(*)[LS_KEY_CHARS + 1])heap_caps_malloc(cap * (LS_KEY_CHARS + 1), MALLOC_CAP_SPIRAM);
    if (!ids || !keys) {
      heap_caps_free(ids); heap_caps_free(keys);
      if (err && err_size) snprintf(err, err_size, "LS-14");
      heap_caps_free(st); return LS_ERR_FULL;
    }
    int ai = 0;
    for (JsonObjectConst sj : archive) {
      const uint32_t id = (uint32_t)(sj["id"] | 0);
      if (!id) { fail(err, err_size, "archive.id", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_BAD_ARG; }
      char key[LS_KEY_CHARS + 1] = "";
      impUnquote(sj["extra"]["ss_key"] | "", key, sizeof(key));
      if (key[0] && strlen(key) != LS_KEY_CHARS) {
        fail(err, err_size, "archive.ss_key", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_BAD_ARG;
      }
      for (int j = 0; j < ai; j++) {
        if (ids[j] == id) { fail(err, err_size, "archive.id", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_DUPLICATE; }
        if (key[0] && strncmp(keys[j], key, LS_KEY_CHARS) == 0) {
          fail(err, err_size, "archive", ai); heap_caps_free(ids); heap_caps_free(keys); heap_caps_free(st); return LS_ERR_DUPLICATE;
        }
      }
      ids[ai] = id;
      memcpy(keys[ai], key, LS_KEY_CHARS);
      keys[ai][LS_KEY_CHARS] = '\0';
      ai++;
    }
    heap_caps_free(ids); heap_caps_free(keys);
  }
  if (dev) {
    if (!archive.isNull() && archive.size() > LS_MAX_ARCHIVE_SPOOLS) {
      if (err && err_size) snprintf(err, err_size, "archive");
      heap_caps_free(st); return LS_ERR_ARCHIVE_FULL;
    }
    if (lsStorageArchiveReset(dev) != LS_OK) {
      if (err && err_size) snprintf(err, err_size, "archive reset");
      heap_caps_free(st); return LS_ERR_IO;
    }
  }
  if (!archive.isNull()) {
    LsStatus ast = LS_OK;
    ImpArch ia = { st, dev, ict };
    importArchiveElements(&doc, archive, ia, &ast);
    if (ast != LS_OK) { heap_caps_free(st); return ast; }
  }
  *out_store = st;
  return LS_OK;
}

LsStatus localImportFromJson(const LsImportIn& in, LsStore** out_store) {
  if (!in.json || !out_store) return LS_ERR_BAD_ARG;
  *out_store = nullptr;
  if (in.err && in.err_size) in.err[0] = '\0';
  JsonDocument filter;
  buildFilters(filter);
  JsonDocument doc(&s_alloc);
  if (deserializeJson(doc, in.json, in.len, DeserializationOption::Filter(filter)) != DeserializationError::Ok) {
    if (in.err && in.err_size) snprintf(in.err, in.err_size, "json");
    if (in.dev && in.dev->import_archive) lsStorageImportStageAbort(in.dev);
    return LS_ERR_CORRUPT;
  }
  if (in.dev && !in.dev->import_archive) {
    if (lsStorageImportStagePrepare(in.dev) != LS_OK) {
      if (in.err && in.err_size) snprintf(in.err, in.err_size, "stage");
      return LS_ERR_IO;
    }
  }
  const LsStatus st = importBody(doc, in.dev, in.err, in.err_size, out_store);
  if (st != LS_OK && in.dev && in.dev->import_archive) lsStorageImportStageAbort(in.dev);
  return st;
}
