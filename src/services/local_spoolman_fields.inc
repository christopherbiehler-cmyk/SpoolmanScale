// Extra fields, comments and field definitions for the local emulator.

struct LsParseArgs {
  const LsSpoolmanCtx* ctx;
  const uint8_t* body;
  size_t len;
};

static bool isReservedExtraKey(const char* k) {
  return !strcmp(k, "ss_key") || !strcmp(k, "ss_old_ids");
}

static bool extraKeyDefined(const LsStore* store, uint8_t target, const char* key) {
  return lsStoreFindFieldDef(store, target, key) >= 0;
}

static bool extraValueValid(const LsStore* store, uint8_t target, const char* key,
                            const char* val) {
  const int slot = lsStoreFindFieldDef(store, target, key);
  if (slot < 0) return strcmp(key, "app_id") == 0;
  LsFieldDef fd;
  if (lsStoreGetFieldDef(store, slot, fd) != LS_OK) return true;
  char v[LS_EXTRA_VALUE_MAX + 1u];
  snprintf(v, sizeof(v), "%s", val ? val : "");
  const size_t len = strlen(v);
  if (len >= 2 && v[0] == '"' && v[len - 1] == '"') {
    memmove(v, v + 1, len - 2);
    v[len - 2] = '\0';
  }
  if (fd.field_type == LS_FT_INT || fd.field_type == LS_FT_INT_RANGE) {
    char* end = nullptr;
    (void)strtol(v, &end, 10);
    return v[0] && end && *end == '\0';
  }
  if (fd.field_type == LS_FT_FLOAT || fd.field_type == LS_FT_FLOAT_RANGE) {
    char* end = nullptr;
    (void)strtod(v, &end);
    return v[0] && end && *end == '\0';
  }
  if (fd.field_type == LS_FT_BOOL) {
    return !strcmp(v, "true") || !strcmp(v, "false") || !strcmp(v, "1") || !strcmp(v, "0");
  }
  if (fd.field_type == LS_FT_CHOICE && fd.choices[0]) {
    char list[LS_FIELDDEF_CHOICES_MAX];
    snprintf(list, sizeof(list), ",%s,", fd.choices);
    char pat[LS_FIELDDEF_CHOICES_MAX + 8];
    snprintf(pat, sizeof(pat), ",%s,", v);
    return strstr(list, pat) != nullptr;
  }
  return true;
}

// Merges the top-level "extra" object of a PATCH/POST body into ex. Values
// follow Spoolman's convention: strings hold JSON text, null removes.
static int applyExtraBody(const LsParseArgs& a, uint8_t target, LsExtra& ex, Jw& w) {
  const char* s = nullptr;
  size_t n = 0;
  if (!lsBodyValueSpan(a.body, a.len, "extra", &s, &n)) return 0;
  if (n == 4 && strncmp(s, "null", 4) == 0) return 0;
  if (s[0] != '{') return err(&w, 400, "", "extra must be an object");
  LsJsonIter it = { s + 1, s + n - 1, true };
  for (;;) {
    char key[LS_EXTRA_KEY_MAX + 1u];
    const char* vs = nullptr; size_t vl = 0;
    if (!lsJsonNextObjectMember(&it, key, sizeof(key), &vs, &vl)) break;
    if (isReservedExtraKey(key)) continue;
    if (vl == 4 && strncmp(vs, "null", 4) == 0) {
      (void)lsExtraRemove(&ex, key);
      continue;
    }
    if (!extraKeyDefined(a.ctx->store, target, key) && strcmp(key, "app_id") != 0)
      return err(&w, 400, "", "unknown extra field");
    char val[LS_EXTRA_VALUE_MAX + 1u];
    val[0] = '\0';
    if (vs[0] == '"') {
      if (!lsJsonDecodeString(vs, vl, val, sizeof(val), nullptr))
        return err(&w, 400, "", "bad extra value");
    } else {
      const size_t c = vl < sizeof(val) - 1 ? vl : sizeof(val) - 1;
      memcpy(val, vs, c); val[c] = '\0';
    }
    if (!extraValueValid(a.ctx->store, target, key, val))
      return err(&w, 400, "", "invalid extra value");
    if (strlen(key) > LS_EXTRA_KEY_MAX || !lsExtraSet(&ex, key, val))
      return err(&w, 422, "", "extra too large");
  }
  return 0;
}

static bool bodyOptionalString(const uint8_t* body, size_t len, const char* key,
                               char* out, size_t out_size, bool* present, bool* is_null) {
  if (out && out_size) out[0] = '\0';
  if (present) *present = false;
  if (is_null) *is_null = false;
  const char* s = nullptr; size_t n = 0;
  if (!lsBodyValueSpan(body, len, key, &s, &n)) return false;
  if (present) *present = true;
  if (n == 4 && strncmp(s, "null", 4) == 0) { if (is_null) *is_null = true; return true; }
  if (n == 0 || s[0] != '"') return false;
  return lsJsonDecodeString(s, n, out, out_size, nullptr);
}

static bool bodyOptionalNum(const uint8_t* body, size_t len, const char* key,
                            float* out, bool* present, bool* is_null) {
  if (present) *present = false;
  if (is_null) *is_null = false;
  const char* s = nullptr; size_t n = 0;
  if (!lsBodyValueSpan(body, len, key, &s, &n)) return false;
  if (present) *present = true;
  if (n == 4 && strncmp(s, "null", 4) == 0) { if (is_null) *is_null = true; return true; }
  char tmp[32];
  const size_t c = n < sizeof(tmp) - 1 ? n : sizeof(tmp) - 1;
  memcpy(tmp, s, c); tmp[c] = '\0';
  *out = (float)atof(tmp);
  return true;
}

static void normalizeHexColor(const char* in, char* out, size_t out_size) {
  if (!out || out_size == 0) return;
  out[0] = '\0';
  if (!in) return;
  const char* p = in;
  if (*p == '#') p++;
  size_t o = 0;
  for (; *p && o + 1 < out_size; p++) {
    char c = *p;
    if (c >= 'a' && c <= 'f') c = (char)(c - 'a' + 'A');
    if ((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F')) out[o++] = c;
  }
  out[o] = '\0';
}

static void normalizeHexList(const char* in, char* out, size_t out_size) {
  if (!out || out_size == 0) return;
  out[0] = '\0';
  if (!in) return;
  char part[16];
  size_t o = 0;
  const char* p = in;
  while (*p && o + 1 < out_size) {
    size_t j = 0;
    while (*p && *p != ',' && j + 1 < sizeof(part)) {
      if (*p != ' ' && *p != '#') part[j++] = *p;
      p++;
    }
    part[j] = '\0';
    if (j) {
      char norm[16];
      normalizeHexColor(part, norm, sizeof(norm));
      const size_t n = strlen(norm);
      if (o && o + 1 < out_size) out[o++] = ',';
      for (size_t i = 0; i < n && o + 1 < out_size; i++) out[o++] = norm[i];
    }
    while (*p && *p != ',') p++;
    if (*p == ',') p++;
  }
  out[o] = '\0';
}

static void payloadFromFd(const LsFieldDef& fd, uint8_t out[LS_FIELD_DEF_RECORD_BYTES + LS_FIELDDEF_CHOICES_MAX]) {
  memset(out, 0, LS_FIELD_DEF_RECORD_BYTES + LS_FIELDDEF_CHOICES_MAX);
  (void)lsFieldDefEncode(fd, out, LS_FIELD_DEF_RECORD_BYTES);
  memcpy(out + LS_FIELD_DEF_RECORD_BYTES, fd.choices, LS_FIELDDEF_CHOICES_MAX);
}

static int applyFieldDefBody(const LsParseArgs& a, uint8_t target, const char* key,
                             LsFieldDef& fd, Jw& w) {
  char buf[128];
  if (bodyOptionalString(a.body, a.len, "name", buf, sizeof(buf), nullptr, nullptr) && buf[0]) {
    if (strlen(buf) >= LS_FIELDDEF_NAME_MAX) return err(&w, 422, "", "name too long");
    snprintf(fd.name, sizeof(fd.name), "%s", buf);
  } else if (!fd.name[0]) {
    snprintf(fd.name, sizeof(fd.name), "%s", key);
  }
  if (bodyOptionalString(a.body, a.len, "field_type", buf, sizeof(buf), nullptr, nullptr) && buf[0]) {
    fd.field_type = lsFieldTypeFromName(buf);
  }
  if (bodyOptionalString(a.body, a.len, "default_value", buf, sizeof(buf), nullptr, nullptr)) {
    if (strlen(buf) >= LS_FIELDDEF_DEFAULT_MAX) return err(&w, 422, "", "default too long");
    snprintf(fd.default_value, sizeof(fd.default_value), "%s", buf);
  } else if (!fd.default_value[0]) {
    snprintf(fd.default_value, sizeof(fd.default_value), "\"\"");
  }
  if (bodyOptionalString(a.body, a.len, "unit", buf, sizeof(buf), nullptr, nullptr)) {
    snprintf(fd.unit, sizeof(fd.unit), "%s", buf);
  }
  bool mb = false;
  if (lsBodyBool(a.body, a.len, "multi_choice", &mb)) fd.multi_choice = mb ? 1 : 0;
  bool p = false;
  fd.order = (int16_t)lsBodyNum(a.body, a.len, "order", &p);
  const char* cs = nullptr; size_t cn = 0;
  if (lsBodyValueSpan(a.body, a.len, "choices", &cs, &cn)) {
    if (cn == 4 && strncmp(cs, "null", 4) == 0) fd.choices[0] = '\0';
    else if (!lsJsonParseChoices(cs, cn, fd.choices, sizeof(fd.choices)))
      return err(&w, 400, "", "bad choices");
  }
  fd.target = target;
  fd.entity_type = target;
  return 0;
}

static uint32_t nextFieldDefId(const LsStore* store) {
  uint32_t nid = 0;
  for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
    LsFieldDef t;
    if (lsStoreGetFieldDef(store, (int)i, t) == LS_OK && t.id >= nid) nid = t.id + 1;
  }
  return nid ? nid : 1;
}

static uint32_t nextVendorId(const LsStore* s) {
  uint32_t nid = 0;
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
    LsVendorRec t;
    if (lsStoreGetVendor(s, (int)i, t) == LS_OK && t.id >= nid) nid = t.id + 1;
  }
  return nid ? nid : 1;
}

static uint32_t nextFilamentId(const LsStore* s) {
  uint32_t nid = 0;
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
    LsFilamentRec t;
    if (lsStoreGetFilament(s, (int)i, t) == LS_OK && t.id >= nid) nid = t.id + 1;
  }
  return nid ? nid : 1;
}

static void makeUniqueKey(LsStore* s, uint64_t salt, uint64_t salt2, char out[LS_KEY_CHARS + 1u]) {
  uint64_t bits = salt * 7919u + salt2;
  for (int attempt = 0; attempt < 10000; attempt++) {
    lsKeyMake(bits + (uint64_t)attempt * 104729u, out);
    if (!lsStoreKeyTaken(s, out)) return;
  }
}
