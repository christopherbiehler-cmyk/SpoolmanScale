// Shared JSON import helpers (included by local_import.cpp and local_import_stream.cpp).

static uint32_t impParseTime(const char* s) {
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

static void impMakeKey(const char* src, uint32_t salt, char out[LS_KEY_CHARS + 1]) {
  uint64_t h = 1469598103934665603ull ^ salt;
  for (const unsigned char* p = (const unsigned char*)(src ? src : ""); *p; p++) {
    h ^= *p; h *= 1099511628211ull;
  }
  lsKeyMake(h, out);
}

static void impUnquote(const char* in, char* out, size_t n) {
  if (!in) { if (n) out[0] = '\0'; return; }
  const size_t len = strlen(in);
  if (len >= 2 && in[0] == '"' && in[len - 1] == '"') {
    size_t o = 0;
    for (size_t i = 1; i + 1 < len && o + 1 < n; i++) {
      if (in[i] == '\\' && i + 2 < len) i++;
      out[o++] = in[i];
    }
    out[o] = '\0';
    return;
  }
  snprintf(out, n, "%s", in);
}

static void impReadExtra(LsExtra* ex, JsonObjectConst j) {
  lsExtraClear(ex);
  for (JsonPairConst kv : j) {
    const char* k = kv.key().c_str();
    if (!strcmp(k, "ss_key") || !strcmp(k, "ss_old_ids")) continue;
    if (strlen(k) > LS_EXTRA_KEY_MAX) continue;
    if (kv.value().is<const char*>()) lsExtraSet(ex, k, kv.value().as<const char*>());
  }
}

static void impReadTags(LsStore* st, uint8_t owner_type, uint32_t owner_id, JsonArrayConst tags) {
  for (JsonObjectConst tj : tags) {
    const char* uid = tj["uid"] | "";
    if (!uid[0]) continue;
    const char* fmt = tj["format"] | "ntag";
    if (!fmt[0]) fmt = "ntag";
    const uint32_t added = impParseTime(tj["added"] | "");
    (void)lsStoreTagAdd(st, uid, owner_type, owner_id, fmt, added);
  }
}

static void impReadExtraAndColdFilament(LsFilamentRec* f, JsonObjectConst fj) {
  snprintf(f->article_number, sizeof(f->article_number), "%s", fj["article_number"] | "");
  snprintf(f->external_id, sizeof(f->external_id), "%s", fj["external_id"] | "");
  snprintf(f->multi_color_hexes, sizeof(f->multi_color_hexes), "%s", fj["multi_color_hexes"] | "");
  if (fj["price"].is<float>()) { f->valid |= LS_FILV_PRICE; f->price = fj["price"] | 0.0f; }
  if (fj["extra"].is<JsonObjectConst>()) impReadExtra(&f->extra, fj["extra"].as<JsonObjectConst>());
}

static void impReadColdVendor(LsVendorRec* v, JsonObjectConst vj) {
  snprintf(v->external_id, sizeof(v->external_id), "%s", vj["external_id"] | "");
  if (vj["extra"].is<JsonObjectConst>()) impReadExtra(&v->extra, vj["extra"].as<JsonObjectConst>());
}

static void impReadColdSpool(LsSpoolRec* s, JsonObjectConst sj, bool archive) {
  if (!archive && sj["price"].is<float>()) { s->valid |= LS_SPV_PRICE; s->price = sj["price"] | 0.0f; }
  if (archive && sj["price"].is<float>()) { s->valid |= LS_SPV_PRICE; s->price = sj["price"] | 0.0f; }
  snprintf(s->lot_nr, sizeof(s->lot_nr), "%s", sj["lot_nr"] | "");
  if (sj["extra"].is<JsonObjectConst>()) impReadExtra(&s->extra, sj["extra"].as<JsonObjectConst>());
}

static void impReadSpoolWeights(LsSpoolRec* s, JsonObjectConst sj) {
  const bool hasInit = sj["initial_weight"].is<float>();
  const float init = hasInit ? (sj["initial_weight"] | 0.0f) : 0.0f;
  if (hasInit) { s->valid |= LS_SPV_INITIAL; s->initial_weight = init; }
  if (sj["used_weight"].is<float>()) {
    s->valid |= LS_SPV_USED;
    s->used_weight = sj["used_weight"] | 0.0f;
  } else if (sj["remaining_weight"].is<float>()) {
    const float rem = sj["remaining_weight"] | 0.0f;
    if (hasInit) {
      float u = init - rem;
      if (u < 0.0f) u = 0.0f;
      s->valid |= LS_SPV_USED; s->used_weight = u;
    } else {
      s->valid |= LS_SPV_INITIAL | LS_SPV_USED;
      s->initial_weight = rem; s->used_weight = 0.0f;
    }
  }
  if (sj["spool_weight"].is<float>()) { s->valid |= LS_SPV_SPOOL_WEIGHT; s->spool_weight = sj["spool_weight"] | 0.0f; }
}

static uint8_t impFieldType(const char* name) {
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

static void impReadFieldDef(LsFieldDef* fd, JsonObjectConst dj, int i) {
  fd->id = (uint32_t)(dj["id"] | (i + 1));
  const char* tg = dj["target"] | dj["entity_type"] | "spool";
  fd->target = !strcmp(tg, "filament") ? LS_TYPE_FILAMENT :
               !strcmp(tg, "vendor") ? LS_TYPE_VENDOR : LS_TYPE_SPOOL;
  fd->entity_type = fd->target;
  snprintf(fd->key, sizeof(fd->key), "%s", dj["key"] | "");
  snprintf(fd->name, sizeof(fd->name), "%s", dj["name"] | "");
  snprintf(fd->default_value, sizeof(fd->default_value), "%s", dj["default_value"] | "");
  snprintf(fd->unit, sizeof(fd->unit), "%s", dj["unit"] | "");
  fd->field_type = impFieldType(dj["field_type"] | "text");
  fd->multi_choice = (dj["multi_choice"] | false) ? 1 : 0;
  fd->order = (int16_t)(dj["order"] | 0);
  fd->choices[0] = '\0';
  JsonArrayConst ch = dj["choices"].as<JsonArrayConst>();
  size_t o = 0;
  if (!ch.isNull()) {
    for (JsonVariantConst cv : ch) {
      const char* item = cv | "";
      if (o && o + 1 < sizeof(fd->choices)) fd->choices[o++] = ',';
      for (size_t k = 0; item[k] && o + 1 < sizeof(fd->choices); k++) {
        if (item[k] != ',') fd->choices[o++] = item[k];
      }
    }
    fd->choices[o] = '\0';
  } else if (dj["choices"].is<const char*>()) {
    snprintf(fd->choices, sizeof(fd->choices), "%s", dj["choices"].as<const char*>());
  }
}

static void impNormColor(const char* in, char* out, size_t n) {
  if (!out || n == 0) return;
  out[0] = '\0';
  if (!in) return;
  const char* p = in;
  if (*p == '#') p++;
  size_t o = 0;
  for (; *p && o + 1 < n; p++) {
    char c = *p;
    if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) out[o++] = c;
  }
  out[o] = '\0';
}
