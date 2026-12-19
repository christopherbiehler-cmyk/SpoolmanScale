// Settings, field definitions, vendors and filaments routes.

static bool parseEntityName(const char* s, size_t n, uint8_t* out) {
  if (n == 5 && !strncmp(s, "spool", 5)) { *out = LS_TYPE_SPOOL; return true; }
  if (n == 8 && !strncmp(s, "filament", 8)) { *out = LS_TYPE_FILAMENT; return true; }
  if (n == 6 && !strncmp(s, "vendor", 6)) { *out = LS_TYPE_VENDOR; return true; }
  return false;
}

// ---- settings ----------------------------------------------------------

static void jwSettingObject(Jw* w, const LsSpoolmanCtx& ctx, const char* key) {
  const LsStore* st = ctx.store;
  char inner[160];
  if (!strcmp(key, "base_url")) {
    snprintf(inner, sizeof(inner), "\"%s\"", ctx.base_url ? ctx.base_url : "");
  } else if (!strcmp(key, "currency")) {
    const char* cur = st->setting_currency[0] ? st->setting_currency : "EUR";
    snprintf(inner, sizeof(inner), "\"%s\"", cur);
  } else {
    snprintf(inner, sizeof(inner), "%s", st->setting_round_prices ? "true" : "false");
  }
  jwCh(w, '{');
  jwStr(w, "key"); jwCh(w, ':'); jwStr(w, key); jwCh(w, ',');
  jwStr(w, "value"); jwCh(w, ':'); jwStr(w, inner);
  jwCh(w, '}');
}

static int routeSettingsCollection(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  if (strcmp(req.method, "GET") != 0) return err(&w, 405, "", "method");
  jwCh(&w, '[');
  jwSettingObject(&w, ctx, "base_url"); jwCh(&w, ',');
  jwSettingObject(&w, ctx, "currency"); jwCh(&w, ',');
  jwSettingObject(&w, ctx, "round_prices");
  jwCh(&w, ']');
  return 200;
}

static bool stripJsonQuotes(const char* in, char* out, size_t n) {
  size_t len = strlen(in);
  if (len >= 2 && in[0] == '"' && in[len - 1] == '"') {
    memmove(out, in + 1, len - 2);
    out[len - 2] = '\0';
    return len - 2 < n;
  }
  snprintf(out, n, "%s", in);
  return true;
}

static int routeSettingOne(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const char* key = req.path + strlen("/api/v1/setting/");
  if (!strcmp(req.method, "GET")) {
    if (strcmp(key, "base_url") && strcmp(key, "currency") && strcmp(key, "round_prices"))
      return err(&w, 404, "", "unknown setting");
    jwSettingObject(&w, ctx, key);
    return 200;
  }
  if (strcmp(req.method, "POST") != 0 && strcmp(req.method, "PUT") != 0)
    return err(&w, 405, "", "method");
  uint8_t which = 0;
  if (!strcmp(key, "currency")) which = 1;
  else if (!strcmp(key, "round_prices")) which = 2;
  else if (!strcmp(key, "base_url")) return err(&w, 501, "", "base_url is stored on the scale");
  else return err(&w, 404, "", "unknown setting");
  const char* vs = nullptr; size_t vn = 0;
  if (!lsBodyValueSpan(req.body, req.body_len, "value", &vs, &vn))
    return err(&w, 422, "", "value missing");
  char tok[64];
  if (vs[0] == '"') {
    if (!lsJsonDecodeString(vs, vn, tok, sizeof(tok), nullptr))
      return err(&w, 400, "", "bad value");
  } else {
    const size_t c = vn < sizeof(tok) - 1 ? vn : sizeof(tok) - 1;
    memcpy(tok, vs, c); tok[c] = '\0';
  }
  char val[32];
  if (which == 1) {
    if (!stripJsonQuotes(tok, val, sizeof(val)) || !val[0] || strlen(val) > 7)
      return err(&w, 422, "", "bad currency");
  } else {
    char clean[32];
    stripJsonQuotes(tok, clean, sizeof(clean));
    bool b = false;
    if (!lsParseBoolToken(clean, strlen(clean), &b)) return err(&w, 422, "", "bad bool");
    snprintf(val, sizeof(val), "%s", b ? "true" : "false");
  }
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  uint8_t pay[2 + 32];
  pay[0] = which;
  pay[1] = (uint8_t)strlen(val);
  memcpy(pay + 2, val, pay[1]);
  LsCommit c = { LS_ENTRY_SETTING, seq, pay, (uint16_t)(2 + pay[1]), true };
  const int cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  jwSettingObject(&w, ctx, key);
  return 200;
}

static int routeSettingsRoot(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  if (!strcmp(req.path, "/api/v1/setting") || !strcmp(req.path, "/api/v1/setting/"))
    return routeSettingsCollection(ctx, req, w);
  return routeSettingOne(ctx, req, w);
}

// ---- field definitions -------------------------------------------------

static uint16_t collectFieldValues(const LsSpoolmanCtx& ctx, uint8_t target,
                                   const char* key, char out[][LS_EXTRA_VALUE_MAX + 1u],
                                   uint16_t max, Jw& w) {
  const LsStore* st = ctx.store;
  uint16_t n = 0;
  uint32_t count = target == LS_TYPE_SPOOL ? LS_MAX_ACTIVE_SPOOLS
                 : target == LS_TYPE_FILAMENT ? LS_MAX_FILAMENTS : LS_MAX_VENDORS;
  for (uint32_t i = 0; i < count; i++) {
    LsExtra extra = {};
    if (target == LS_TYPE_SPOOL) {
      LsSpoolRec r;
      if (lsStoreGetSpool(st, (int)i, r) != LS_OK) continue;
      lsColdLoadRec(ctx, LS_TYPE_SPOOL, (int)i, &r);
      extra = r.extra;
    } else if (target == LS_TYPE_FILAMENT) {
      LsFilamentRec r;
      if (lsStoreGetFilament(st, (int)i, r) != LS_OK) continue;
      lsColdLoadRec(ctx, LS_TYPE_FILAMENT, (int)i, &r);
      extra = r.extra;
    } else {
      LsVendorRec r;
      if (lsStoreGetVendor(st, (int)i, r) != LS_OK) continue;
      lsColdLoadRec(ctx, LS_TYPE_VENDOR, (int)i, &r);
      extra = r.extra;
    }
    char val[LS_EXTRA_VALUE_MAX + 1u];
    if (!lsExtraGet(&extra, key, val, sizeof(val))) continue;
    bool dup = false;
    for (uint16_t j = 0; j < n; j++) if (!strcmp(out[j], val)) { dup = true; break; }
    if (!dup && n < max) snprintf(out[n++], LS_EXTRA_VALUE_MAX + 1u, "%s", val);
  }
  (void)w;
  return n;
}

static int routeField(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const char* rest = req.path + strlen("/api/v1/field/");
  const char* slash = strchr(rest, '/');
  const size_t en = slash ? (size_t)(slash - rest) : strlen(rest);
  uint8_t target = 0;
  if (!parseEntityName(rest, en, &target)) return err(&w, 404, "", "unknown field target");
  if (!slash) {
    if (strcmp(req.method, "GET") != 0) return err(&w, 405, "", "method");
    jwCh(&w, '[');
    bool first = true;
    for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
      LsFieldDef fd;
      if (lsStoreGetFieldDef(ctx.store, (int)i, fd) != LS_OK || fd.target != target) continue;
      if (!first) jwCh(&w, ',');
      first = false;
      jwFieldDef(&w, fd);
    }
    jwCh(&w, ']');
    return 200;
  }
  const char* key = slash + 1;
  const char* vslash = strchr(key, '/');
  char kbuf[LS_FIELDDEF_KEY_MAX];
  const size_t kn = vslash ? (size_t)(vslash - key) : strlen(key);
  if (kn == 0 || kn >= sizeof(kbuf)) return err(&w, 422, "", "bad field key");
  memcpy(kbuf, key, kn); kbuf[kn] = '\0';
  if (vslash && !strcmp(vslash + 1, "values")) {
    if (strcmp(req.method, "GET") != 0) return err(&w, 405, "", "method");
    const uint16_t maxv = 16;
    char (*vals)[LS_EXTRA_VALUE_MAX + 1u] = (char(*)[LS_EXTRA_VALUE_MAX + 1u])malloc(
        maxv * (LS_EXTRA_VALUE_MAX + 1u));
    if (!vals) return err(&w, 500, "LS-14", "no memory");
    const uint16_t n = collectFieldValues(ctx, target, kbuf, vals, maxv, w);
    jwCh(&w, '[');
    for (uint16_t i = 0; i < n; i++) { if (i) jwCh(&w, ','); jwStr(&w, vals[i]); }
    jwCh(&w, ']');
    free(vals);
    return 200;
  }
  if (vslash) return err(&w, 404, "", "unknown field route");
  int slot = lsStoreFindFieldDef(ctx.store, target, kbuf);
  if (!strcmp(req.method, "GET")) {
    if (slot < 0) return err(&w, 404, "", "field not found");
    LsFieldDef fd;
    (void)lsStoreGetFieldDef(ctx.store, slot, fd);
    jwFieldDef(&w, fd);
    return 200;
  }
  if (!strcmp(req.method, "DELETE")) {
    if (slot < 0) return err(&w, 404, "", "field not found");
    LsFieldDef fd;
    (void)lsStoreGetFieldDef(ctx.store, slot, fd);
    uint8_t pay[5];
    lsPayloadDelete(LS_TYPE_FIELD_DEF, fd.id, pay);
    const uint32_t seq = lsStoreNextSeq(ctx.store);
    LsCommit c = { LS_ENTRY_DELETE, seq, pay, 5, true };
    const int cc = commitEntry(ctx, w, c);
    if (cc) return cc;
    jwRaw(&w, "{}");
    return 200;
  }
  if (strcmp(req.method, "POST") != 0 && strcmp(req.method, "PUT") != 0)
    return err(&w, 405, "", "method");
  LsFieldDef fd = {};
  if (slot >= 0) (void)lsStoreGetFieldDef(ctx.store, slot, fd);
  if (!fd.key[0]) snprintf(fd.key, sizeof(fd.key), "%s", kbuf);
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  const int pe = applyFieldDefBody(pa, target, kbuf, fd, w);
  if (pe) return pe;
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  fd.id = fd.id ? fd.id : nextFieldDefId(ctx.store);
  fd.target = target;
  fd.entity_type = target;
  fd.rev_seq = seq;
  fd.updated_at = seq;
  uint8_t pay[LS_FIELD_DEF_RECORD_BYTES + LS_FIELDDEF_CHOICES_MAX];
  payloadFromFd(fd, pay);
  LsCommit c = { LS_ENTRY_NEW_FIELD_DEF, seq, pay, sizeof(pay), true };
  const int cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  jwFieldDef(&w, fd);
  return 200;
}

// ---- comments ----------------------------------------------------------

static char* g_comment_buf = nullptr;

static char* commentInputBuf() {
  if (!g_comment_buf) {
#if defined(ESP_PLATFORM)
    g_comment_buf = (char*)heap_caps_malloc(LS_COMMENT_BUF_BYTES, MALLOC_CAP_SPIRAM);
#else
    g_comment_buf = (char*)malloc(LS_COMMENT_BUF_BYTES);
#endif
  }
  return g_comment_buf;
}

static int parseCommentBody(const uint8_t* body, size_t len, bool* present, const char** text) {
  *present = false;
  *text = "";
  const char* s = nullptr; size_t n = 0;
  if (!lsBodyValueSpan(body, len, "comment", &s, &n)) return 0;
  char* in = commentInputBuf();
  if (!in) return 500;
  *present = true;
  if (n == 4 && strncmp(s, "null", 4) == 0) { in[0] = '\0'; *text = in; return 0; }
  if (n == 0 || s[0] != '"') return 400;
  if (!lsJsonDecodeString(s, n, in, LS_COMMENT_BUF_BYTES, nullptr)) return 400;
  if (!lsCommentValid(in)) return 422;
  *text = in;
  return 0;
}

static int applyCommentOnSave(const LsSpoolmanCtx& ctx, uint8_t type, int slot,
                              bool present, int perr, const char* text, Jw& w) {
  if (!present) return 0;
  if (perr == 400) return err(&w, 400, "", "bad comment");
  if (perr == 422) return err(&w, 422, "LS-23", "comment too long");
  if (!lsCommentSet(ctx, type, slot, text)) return err(&w, 500, "LS-14", "comment write");
  return 0;
}

// ---- vendors -----------------------------------------------------------

static bool hasFreeVendorSlot(const LsStore* s) {
  LsVendorRec t;
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++)
    if (lsStoreGetVendor(s, (int)i, t) != LS_OK) return true;
  return false;
}

static int routeVendorCollection(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  if (!strcmp(req.method, "GET")) {
    char want[LS_VENDOR_NAME_MAX];
    const bool byName = lsQueryExact(req.query, "name", want, sizeof(want));
    jwCh(&w, '[');
    bool first = true;
    for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
      LsVendorRec v;
      if (lsStoreGetVendor(ctx.store, (int)i, v) != LS_OK) continue;
      if (byName && strcasecmp(v.name, want) != 0) continue;
      lsColdLoadRec(ctx, LS_TYPE_VENDOR, (int)i, &v);
      if (!first) jwCh(&w, ',');
      first = false;
      emitVendorJson(ctx, w, v, (int)i);
    }
    jwCh(&w, ']');
    return 200;
  }
  if (strcmp(req.method, "POST") != 0) return err(&w, 405, "", "method");
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  LsVendorRec v = {};
  if (!lsBodyStrDecoded(req.body, req.body_len, "name", v.name, sizeof(v.name)) || !v.name[0])
    return err(&w, 422, "", "name missing");
  if (!hasFreeVendorSlot(ctx.store)) return err(&w, 422, "LS-09", "vendor limit");
  char ext[LS_VENDOR_EXTID_MAX];
  if (bodyOptionalString(req.body, req.body_len, "external_id", ext, sizeof(ext), nullptr, nullptr))
    snprintf(v.external_id, sizeof(v.external_id), "%s", ext);
  bool p = false, isNull = false; float ew = 0;
  if (bodyOptionalNum(req.body, req.body_len, "empty_spool_weight", &ew, &p, &isNull) && p && !isNull && ew > 0) {
    v.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT; v.empty_spool_weight = ew;
  }
  bool cp = false; const char* ctext = "";
  const int cerr = parseCommentBody(req.body, req.body_len, &cp, &ctext);
  if (cerr) return err(&w, cerr == 422 ? 422 : 400, cerr == 422 ? "LS-23" : "", "comment");
  int cc = applyExtraBody(pa, LS_TYPE_VENDOR, v.extra, w);
  if (cc) return cc;
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  v.id = nextVendorId(ctx.store);
  v.rev_seq = seq;
  v.updated_at = nextStamp(0);
  makeUniqueKey(ctx.store, seq, 13u, v.ss_key);
  uint8_t rec[LS_VENDOR_RECORD_BYTES];
  if (lsVendorEncode(v, rec, sizeof(rec)) != LS_OK) return err(&w, 500, "LS-14", "encode");
  LsCommit c = { LS_ENTRY_NEW_VENDOR, seq, rec, sizeof(rec), true };
  cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  const int slot = lsStoreFindVendorById(ctx.store, v.id);
  if (slot < 0) return err(&w, 500, "LS-14", "slot");
  (void)lsColdSaveRec(ctx, LS_TYPE_VENDOR, slot, &v);
  cc = applyCommentOnSave(ctx, LS_TYPE_VENDOR, slot, cp, cerr, ctext, w);
  if (cc) return cc;
  if (!cp) (void)lsCommentSet(ctx, LS_TYPE_VENDOR, slot, "");
  emitVendorJson(ctx, w, v, slot);
  return 201;
}

static int routeVendorOne(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const uint32_t id = (uint32_t)atol(req.path + strlen("/api/v1/vendor/"));
  const int slot = lsStoreFindVendorById(ctx.store, id);
  if (slot < 0) return err(&w, 404, "", "vendor not found");
  LsVendorRec v;
  (void)lsStoreGetVendor(ctx.store, slot, v);
  lsColdLoadRec(ctx, LS_TYPE_VENDOR, slot, &v);
  if (!strcmp(req.method, "GET")) { emitVendorJson(ctx, w, v, slot); return 200; }
  if (!strcmp(req.method, "DELETE")) return deleteTarget(ctx, LS_TYPE_VENDOR, id, w);
  if (strcmp(req.method, "PATCH") != 0) return err(&w, 405, "", "method");
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  LsVendorRec before = v, after = v;
  char buf[LS_VENDOR_NAME_MAX];
  if (bodyOptionalString(req.body, req.body_len, "name", buf, sizeof(buf), nullptr, nullptr) && buf[0])
    snprintf(after.name, sizeof(after.name), "%s", buf);
  bool p = false, isNull = false; float ew = 0;
  if (bodyOptionalNum(req.body, req.body_len, "empty_spool_weight", &ew, &p, &isNull) && p) {
    if (isNull || ew <= 0) after.valid &= ~LS_VENV_EMPTY_SPOOL_WEIGHT;
    else { after.valid |= LS_VENV_EMPTY_SPOOL_WEIGHT; after.empty_spool_weight = ew; }
  }
  char ext[LS_VENDOR_EXTID_MAX];
  bool present = false, nnull = false;
  if (bodyOptionalString(req.body, req.body_len, "external_id", ext, sizeof(ext), &present, &nnull) && present)
    snprintf(after.external_id, sizeof(after.external_id), "%s", nnull ? "" : ext);
  bool cp = false; const char* ctext = "";
  const int cerr = parseCommentBody(req.body, req.body_len, &cp, &ctext);
  if (cerr) return err(&w, cerr == 422 ? 422 : 400, cerr == 422 ? "LS-23" : "", "comment");
  int cc = applyExtraBody(pa, LS_TYPE_VENDOR, after.extra, w);
  if (cc) return cc;
  after.updated_at = nextStamp(before.updated_at);
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  after.rev_seq = seq;
  uint8_t pay[256]; size_t plen = 0;
  if (!lsPatchEncodeVendor(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
  LsCommit c = { LS_ENTRY_FIELDS, seq, pay, (uint16_t)plen, true };
  cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  (void)lsColdSaveRec(ctx, LS_TYPE_VENDOR, slot, &after);
  cc = applyCommentOnSave(ctx, LS_TYPE_VENDOR, slot, cp, cerr, ctext, w);
  if (cc) return cc;
  emitVendorJson(ctx, w, after, slot);
  return 200;
}

// ---- filaments ---------------------------------------------------------

static int applyFilamentFields(const LsParseArgs& a, LsFilamentRec& f, bool creating, Jw& w) {
  char buf[LS_FIL_MULTI_MAX];
  if (bodyOptionalString(a.body, a.len, "name", buf, sizeof(buf), nullptr, nullptr)) {
    if (strlen(buf) >= LS_FIL_NAME_MAX) return err(&w, 422, "", "name too long");
    snprintf(f.name, sizeof(f.name), "%s", buf);
  }
  if (creating && !f.name[0]) return err(&w, 422, "", "name missing");
  if (bodyOptionalString(a.body, a.len, "material", buf, sizeof(buf), nullptr, nullptr))
    snprintf(f.material, sizeof(f.material), "%s", buf);
  bool p = false, isNull = false; float num = 0;
  if (bodyOptionalNum(a.body, a.len, "vendor_id", &num, &p, &isNull) && p && !isNull)
    f.vendor_id = (uint32_t)num;
  if (bodyOptionalNum(a.body, a.len, "density", &num, &p, &isNull) && p && !isNull) f.density = num;
  if (bodyOptionalNum(a.body, a.len, "diameter", &num, &p, &isNull) && p && !isNull) f.diameter = num;
  if (bodyOptionalNum(a.body, a.len, "price", &num, &p, &isNull) && p) {
    if (isNull) f.valid &= ~LS_FILV_PRICE; else { f.valid |= LS_FILV_PRICE; f.price = num; }
  }
  if (bodyOptionalNum(a.body, a.len, "weight", &num, &p, &isNull) && p) {
    if (isNull) f.valid &= ~LS_FILV_WEIGHT; else { f.valid |= LS_FILV_WEIGHT; f.weight = num; }
  }
  if (bodyOptionalNum(a.body, a.len, "spool_weight", &num, &p, &isNull) && p) {
    if (isNull) f.valid &= ~LS_FILV_SPOOL_WEIGHT; else { f.valid |= LS_FILV_SPOOL_WEIGHT; f.spool_weight = num; }
  }
  if (bodyOptionalNum(a.body, a.len, "settings_extruder_temp", &num, &p, &isNull) && p) {
    if (isNull) f.valid &= ~LS_FILV_EXTRUDER_TEMP; else { f.valid |= LS_FILV_EXTRUDER_TEMP; f.extruder_temp = (int16_t)num; }
  }
  if (bodyOptionalNum(a.body, a.len, "settings_bed_temp", &num, &p, &isNull) && p) {
    if (isNull) f.valid &= ~LS_FILV_BED_TEMP; else { f.valid |= LS_FILV_BED_TEMP; f.bed_temp = (int16_t)num; }
  }
  char s[LS_FIL_EXTID_MAX];
  bool present = false, nnull = false;
  if (bodyOptionalString(a.body, a.len, "external_id", s, sizeof(s), &present, &nnull) && present)
    snprintf(f.external_id, sizeof(f.external_id), "%s", nnull ? "" : s);
  if (bodyOptionalString(a.body, a.len, "article_number", s, sizeof(s), &present, &nnull) && present)
    snprintf(f.article_number, sizeof(f.article_number), "%s", nnull ? "" : s);
  if (bodyOptionalString(a.body, a.len, "color_hex", s, sizeof(s), &present, &nnull) && present) {
    char norm[LS_FIL_COLOR_MAX];
    normalizeHexColor(s, norm, sizeof(norm));
    snprintf(f.color_hex, sizeof(f.color_hex), "%s", nnull ? "" : norm);
  }
  if (bodyOptionalString(a.body, a.len, "multi_color_hexes", s, sizeof(s), &present, &nnull) && present) {
    char norm[LS_FIL_MULTI_MAX];
    normalizeHexList(s, norm, sizeof(norm));
    snprintf(f.multi_color_hexes, sizeof(f.multi_color_hexes), "%s", nnull ? "" : norm);
  }
  if (bodyOptionalString(a.body, a.len, "multi_color_direction", s, sizeof(s), &present, &nnull) && present)
    snprintf(f.multi_color_direction, sizeof(f.multi_color_direction), "%s", nnull ? "" : s);
  if (creating) lsFilamentApplyDefaults(&f);
  const int ec = applyExtraBody(a, LS_TYPE_FILAMENT, f.extra, w);
  if (ec) return ec;
  return 0;
}

static bool hasFreeFilamentSlot(const LsStore* s) {
  LsFilamentRec t;
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++)
    if (lsStoreGetFilament(s, (int)i, t) != LS_OK) return true;
  return false;
}

static int routeFilamentCollection(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  if (!strcmp(req.method, "GET")) {
    char wantExt[LS_FIL_EXTID_MAX], wantArt[LS_FIL_ARTICLE_MAX];
    const bool byExt = lsQueryExact(req.query, "external_id", wantExt, sizeof(wantExt));
    const bool byArt = lsQueryExact(req.query, "article_number", wantArt, sizeof(wantArt));
    jwCh(&w, '[');
    bool first = true;
    for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
      LsFilamentRec f;
      if (lsStoreGetFilament(ctx.store, (int)i, f) != LS_OK) continue;
      lsColdLoadRec(ctx, LS_TYPE_FILAMENT, (int)i, &f);
      if (byExt && strcmp(f.external_id, wantExt) != 0) continue;
      if (byArt && strcmp(f.article_number, wantArt) != 0) continue;
      LsVendorRec v = {}; int vslot = -1;
      if (f.vendor_id) {
        vslot = lsStoreFindVendorById(ctx.store, f.vendor_id);
        if (vslot >= 0) { (void)lsStoreGetVendor(ctx.store, vslot, v); lsColdLoadRec(ctx, LS_TYPE_VENDOR, vslot, &v); }
      }
      if (!first) jwCh(&w, ',');
      first = false;
      emitFilamentJson(ctx, w, f, vslot >= 0 ? &v : nullptr, (int)i, vslot);
    }
    jwCh(&w, ']');
    return 200;
  }
  if (strcmp(req.method, "POST") != 0) return err(&w, 405, "", "method");
  if (!hasFreeFilamentSlot(ctx.store)) return err(&w, 422, "LS-09", "filament limit");
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  LsFilamentRec f = {};
  int cc = applyFilamentFields(pa, f, true, w);
  if (cc) return cc;
  bool cp = false; const char* ctext = "";
  const int cerr = parseCommentBody(req.body, req.body_len, &cp, &ctext);
  if (cerr) return err(&w, cerr == 422 ? 422 : 400, cerr == 422 ? "LS-23" : "", "comment");
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  f.id = nextFilamentId(ctx.store);
  f.rev_seq = seq;
  f.updated_at = nextStamp(0);
  makeUniqueKey(ctx.store, seq, 29u, f.ss_key);
  uint8_t rec[LS_FILAMENT_RECORD_BYTES];
  if (lsFilamentEncode(f, rec, sizeof(rec)) != LS_OK) return err(&w, 500, "LS-14", "encode");
  LsCommit c = { LS_ENTRY_NEW_FILAMENT, seq, rec, sizeof(rec), true };
  cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  const int slot = lsStoreFindFilamentById(ctx.store, f.id);
  if (slot < 0) return err(&w, 500, "LS-14", "slot");
  (void)lsColdSaveRec(ctx, LS_TYPE_FILAMENT, slot, &f);
  cc = applyCommentOnSave(ctx, LS_TYPE_FILAMENT, slot, cp, cerr, ctext, w);
  if (cc) return cc;
  if (!cp) (void)lsCommentSet(ctx, LS_TYPE_FILAMENT, slot, "");
  LsVendorRec v = {}; int vslot = -1;
  if (f.vendor_id) {
    vslot = lsStoreFindVendorById(ctx.store, f.vendor_id);
    if (vslot >= 0) { (void)lsStoreGetVendor(ctx.store, vslot, v); lsColdLoadRec(ctx, LS_TYPE_VENDOR, vslot, &v); }
  }
  emitFilamentJson(ctx, w, f, vslot >= 0 ? &v : nullptr, slot, vslot);
  return 201;
}

static int routeFilamentOne(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const char* rest = req.path + strlen("/api/v1/filament/");
  char seg[24]; size_t si = 0;
  while (rest[si] && rest[si] != '/' && si + 1 < sizeof(seg)) { seg[si] = rest[si]; si++; }
  seg[si] = '\0';
  const uint32_t id = (uint32_t)atol(seg);
  const char* tail = rest + si;
  if (tail[0] == '/' && !strncmp(tail + 1, "tag", 3)) return routeFilamentTag(ctx, req, w, id, tail);
  const int slot = lsStoreFindFilamentById(ctx.store, id);
  if (slot < 0) return err(&w, 404, "", "filament not found");
  LsFilamentRec f;
  (void)lsStoreGetFilament(ctx.store, slot, f);
  lsColdLoadRec(ctx, LS_TYPE_FILAMENT, slot, &f);
  LsVendorRec v = {}; int vslot = -1;
  if (f.vendor_id) {
    vslot = lsStoreFindVendorById(ctx.store, f.vendor_id);
    if (vslot >= 0) { (void)lsStoreGetVendor(ctx.store, vslot, v); lsColdLoadRec(ctx, LS_TYPE_VENDOR, vslot, &v); }
  }
  if (!strcmp(req.method, "GET")) {
    emitFilamentJson(ctx, w, f, vslot >= 0 ? &v : nullptr, slot, vslot);
    return 200;
  }
  if (!strcmp(req.method, "DELETE")) return deleteTarget(ctx, LS_TYPE_FILAMENT, id, w);
  if (strcmp(req.method, "PATCH") != 0) return err(&w, 405, "", "method");
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  LsFilamentRec before = f, after = f;
  int cc = applyFilamentFields(pa, after, false, w);
  if (cc) return cc;
  bool cp = false; const char* ctext = "";
  const int cerr = parseCommentBody(req.body, req.body_len, &cp, &ctext);
  if (cerr) return err(&w, cerr == 422 ? 422 : 400, cerr == 422 ? "LS-23" : "", "comment");
  after.updated_at = nextStamp(before.updated_at);
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  after.rev_seq = seq;
  uint8_t pay[384]; size_t plen = 0;
  if (!lsPatchEncodeFilament(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
  LsCommit c = { LS_ENTRY_FIELDS, seq, pay, (uint16_t)plen, true };
  cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  (void)lsColdSaveRec(ctx, LS_TYPE_FILAMENT, slot, &after);
  cc = applyCommentOnSave(ctx, LS_TYPE_FILAMENT, slot, cp, cerr, ctext, w);
  if (cc) return cc;
  if (after.vendor_id != f.vendor_id) {
    v = {}; vslot = -1;
    if (after.vendor_id) {
      vslot = lsStoreFindVendorById(ctx.store, after.vendor_id);
      if (vslot >= 0) { (void)lsStoreGetVendor(ctx.store, vslot, v); lsColdLoadRec(ctx, LS_TYPE_VENDOR, vslot, &v); }
    }
  }
  emitFilamentJson(ctx, w, after, vslot >= 0 ? &v : nullptr, slot, vslot);
  return 200;
}
