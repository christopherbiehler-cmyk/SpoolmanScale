// Spool routes: list, create, single spool, measure and PATCH.

static bool hasFreeSpoolSlot(const LsStore* s) {
  LsSpoolRec t;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++)
    if (lsStoreGetSpool(s, (int)i, t) != LS_OK) return true;
  return false;
}

static bool spoolPassesFilters(const LsSpoolmanCtx& ctx, uint32_t id, const char* key,
                               const char* tag, const char* wantKey) {
  if (wantKey && strncmp(key, wantKey, LS_KEY_CHARS) != 0) return false;
  if (tag) {
    uint8_t otype = 0; uint32_t oid = 0;
    if (!lsStoreTagOwner(ctx.store, tag, &otype, &oid)) return false;
    if (otype != LS_TYPE_SPOOL || oid != id) return false;
  }
  return true;
}

static int emitActiveSpool(const LsSpoolmanCtx& ctx, Jw& w, int slot, const LsSpoolRec& s) {
  LsFilVendor fv;
  lsLoadFilVendor(ctx, ctx.store, s.filament_id, fv);
  emitSpoolJson(ctx, w, s, &fv.f, &fv.v, fv.fslot, fv.vslot, (uint32_t)slot, 0, false);
  return 200;
}

static int emitArchivedSpool(const LsSpoolmanCtx& ctx, Jw& w, uint32_t aidx) {
  if (!ctx.archive_read) return err(&w, 404, "", "spool not found");
  LsSpoolRec s = {}; LsFilamentRec f = {}; LsVendorRec v = {};
  if (!ctx.archive_read(ctx.store, aidx, &s, &f, &v)) return err(&w, 404, "", "spool not found");
  s.archived = 1;
  emitSpoolJson(ctx, w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, -1, -1,
                0xFFFFFFFFu, aidx, true);
  return 200;
}

static int routeSpoolList(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const char* q = req.query ? req.query : "";
  const bool arch = lsQueryAllowArchived(q);
  char tag[80] = "";
  const bool hasTag = lsQueryCopy(q, "tag", tag, sizeof(tag));
  char wantKey[LS_KEY_CHARS + 8] = "";
  const bool hasKey = lsQueryExact(q, "extra.ss_key", wantKey, sizeof(wantKey));
  char sort[16] = "";
  (void)lsQueryCopy(q, "sort", sort, sizeof(sort));
  char lim[16] = "";
  const int limit = lsQueryCopy(q, "limit", lim, sizeof(lim)) ? atoi(lim) : 0;
  const bool desc = strcmp(sort, "id:desc") == 0;
  jwCh(&w, '[');
  bool first = true;
  int emitted = 0;
  const uint32_t archN = (arch && ctx.archive && ctx.archive_read) ? ctx.archive->count : 0;
  if (!desc) {
    for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS && !(limit > 0 && emitted >= limit); i++) {
      LsSpoolRec s;
      if (lsStoreGetSpool(ctx.store, (int)i, s) != LS_OK) continue;
      if (s.archived && !arch) continue;
      if (hasTag && !lsSpoolHasTag(ctx.store, s, tag)) continue;
      if (!spoolPassesFilters(ctx, s.id, s.ss_key, nullptr, hasKey ? wantKey : nullptr)) continue;
      lsColdLoadRec(ctx, LS_TYPE_SPOOL, (int)i, &s);
      if (!first) jwCh(&w, ',');
      first = false;
      if (s.archived) {
        LsFilVendor fv; lsLoadFilVendor(ctx, ctx.store, s.filament_id, fv);
        s.archived = 1;
        emitSpoolJson(ctx, w, s, &fv.f, &fv.v, fv.fslot, fv.vslot, (uint32_t)i, 0, false);
      } else {
        emitActiveSpool(ctx, w, (int)i, s);
      }
      emitted++;
    }
    for (uint32_t i = 0; i < archN && !(limit > 0 && emitted >= limit); i++) {
      char k[LS_KEY_CHARS + 1u];
      lsArchiveIndexEntryKey(&ctx.archive->entries[i], k);
      const uint32_t id = ctx.archive->entries[i].spool_id;
      if (!spoolPassesFilters(ctx, id, k, hasTag ? tag : nullptr, hasKey ? wantKey : nullptr)) continue;
      LsSpoolRec s = {}; LsFilamentRec f = {}; LsVendorRec v = {};
      if (!ctx.archive_read(ctx.store, i, &s, &f, &v)) continue;
      s.archived = 1;
      if (!first) jwCh(&w, ',');
      first = false;
      emitSpoolJson(ctx, w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, -1, -1, 0xFFFFFFFFu, i, true);
      emitted++;
    }
  } else {
    uint32_t lastId = 0xFFFFFFFFu;
    for (;;) {
      if (limit > 0 && emitted >= limit) break;
      bool found = false;
      uint32_t bestId = 0;
      int bestActive = -1;
      int bestArch = -1;
      for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
        LsSpoolRec s;
        if (lsStoreGetSpool(ctx.store, (int)i, s) != LS_OK) continue;
        if (s.archived && !arch) continue;
        if (s.id >= lastId) continue;
        if (found && s.id <= bestId) continue;
        if (hasTag && !lsSpoolHasTag(ctx.store, s, tag)) continue;
        if (!spoolPassesFilters(ctx, s.id, s.ss_key, nullptr, hasKey ? wantKey : nullptr)) continue;
        found = true; bestId = s.id; bestActive = (int)i; bestArch = -1;
      }
      for (uint32_t i = 0; i < archN; i++) {
        const uint32_t id = ctx.archive->entries[i].spool_id;
        if (id >= lastId) continue;
        if (found && id <= bestId) continue;
        char k[LS_KEY_CHARS + 1u];
        lsArchiveIndexEntryKey(&ctx.archive->entries[i], k);
        if (!spoolPassesFilters(ctx, id, k, hasTag ? tag : nullptr, hasKey ? wantKey : nullptr)) continue;
        found = true; bestId = id; bestActive = -1; bestArch = (int)i;
      }
      if (!found) break;
      if (bestActive >= 0) {
        LsSpoolRec s;
        if (lsStoreGetSpool(ctx.store, bestActive, s) == LS_OK) {
          lsColdLoadRec(ctx, LS_TYPE_SPOOL, bestActive, &s);
          if (!first) jwCh(&w, ',');
          first = false;
          if (s.archived) {
            LsFilVendor fv; lsLoadFilVendor(ctx, ctx.store, s.filament_id, fv);
            emitSpoolJson(ctx, w, s, &fv.f, &fv.v, fv.fslot, fv.vslot, (uint32_t)bestActive, 0, false);
          } else emitActiveSpool(ctx, w, bestActive, s);
          emitted++;
        }
      } else {
        LsSpoolRec s = {}; LsFilamentRec f = {}; LsVendorRec v = {};
        if (ctx.archive_read(ctx.store, (uint32_t)bestArch, &s, &f, &v)) {
          s.archived = 1;
          if (!first) jwCh(&w, ',');
          first = false;
          emitSpoolJson(ctx, w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, -1, -1,
                        0xFFFFFFFFu, (uint32_t)bestArch, true);
          emitted++;
        }
      }
      lastId = bestId;
    }
  }
  jwCh(&w, ']');
  return 200;
}

static int applySpoolPatchFields(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req,
                                 LsSpoolRec& after, Jw& w) {
  bool p = false, isNull = false; float num = 0;
  const bool remP = bodyOptionalNum(req.body, req.body_len, "remaining_weight", &num, &p, &isNull) && p && !isNull;
  const float remVal = num;
  if (remP) {
    // handled below together with used/initial
  }
  bool usedP = false, usedNull = false; float usedVal = 0;
  usedP = bodyOptionalNum(req.body, req.body_len, "used_weight", &usedVal, &p, &isNull) && p;
  usedNull = isNull;
  if (remP && usedP && !usedNull) return err(&w, 422, "", "remaining_weight or used_weight");
  if (bodyOptionalNum(req.body, req.body_len, "initial_weight", &num, &p, &isNull) && p) {
    if (isNull) after.valid &= ~LS_SPV_INITIAL;
    else { after.valid |= LS_SPV_INITIAL; after.initial_weight = num; }
  }
  if (usedP) {
    if (usedNull) after.valid &= ~LS_SPV_USED;
    else { after.valid |= LS_SPV_USED; after.used_weight = usedVal; }
  }
  if (remP) {
    if (!(after.valid & LS_SPV_INITIAL)) {
      after.valid |= LS_SPV_INITIAL; after.initial_weight = remVal;
      after.valid |= LS_SPV_USED; after.used_weight = 0.0f;
    } else {
      float used = after.initial_weight - remVal;
      if (used < 0.0f) used = 0.0f;
      after.valid |= LS_SPV_USED; after.used_weight = used;
    }
  }
  if (bodyOptionalNum(req.body, req.body_len, "spool_weight", &num, &p, &isNull) && p) {
    if (isNull || num <= 0) after.valid &= ~LS_SPV_SPOOL_WEIGHT;
    else { after.valid |= LS_SPV_SPOOL_WEIGHT; after.spool_weight = num; }
  }
  if (bodyOptionalNum(req.body, req.body_len, "price", &num, &p, &isNull) && p) {
    if (isNull) after.valid &= ~LS_SPV_PRICE;
    else { after.valid |= LS_SPV_PRICE; after.price = num; }
  }
  bool present = false, nnull = false;
  char s[LS_FIL_EXTID_MAX];
  if (bodyOptionalString(req.body, req.body_len, "location", s, sizeof(s), &present, &nnull) && present)
    snprintf(after.location, sizeof(after.location), "%s", nnull ? "" : s);
  if (bodyOptionalString(req.body, req.body_len, "lot_nr", s, sizeof(s), &present, &nnull) && present)
    snprintf(after.lot_nr, sizeof(after.lot_nr), "%s", nnull ? "" : s);
  if (bodyOptionalString(req.body, req.body_len, "last_used", s, sizeof(s), &present, &nnull) && present) {
    if (nnull) { after.last_used = 0; after.valid &= ~LS_SPV_LAST_USED; }
    else { after.last_used = lsParseIsoTime(s); after.valid |= LS_SPV_LAST_USED; }
  }
  if (bodyOptionalString(req.body, req.body_len, "first_used", s, sizeof(s), &present, &nnull) && present) {
    if (nnull) { after.first_used = 0; after.valid &= ~LS_SPV_FIRST_USED; }
    else { after.first_used = lsParseIsoTime(s); after.valid |= LS_SPV_FIRST_USED; }
  }
  bool arch = false;
  if (lsBodyBool(req.body, req.body_len, "archived", &arch)) after.archived = arch ? 1 : 0;
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  return applyExtraBody(pa, LS_TYPE_SPOOL, after.extra, w);
}

static int routeSpoolCreate(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  if (!hasFreeSpoolSlot(ctx.store)) return err(&w, 422, "LS-09", "400 active spools; archive a spool first");
  bool p = false, isNull = false; float num = 0;
  if (!bodyOptionalNum(req.body, req.body_len, "filament_id", &num, &p, &isNull) || !p || isNull || num <= 0)
    return err(&w, 422, "", "filament_id missing");
  const uint32_t filament_id = (uint32_t)num;
  const int fslot = lsStoreFindFilamentById(ctx.store, filament_id);
  if (fslot < 0) return err(&w, 422, "", "filament not found");
  LsFilamentRec fil;
  (void)lsStoreGetFilament(ctx.store, fslot, fil);
  LsSpoolRec s = {};
  s.filament_id = filament_id;
  s.valid |= LS_SPV_FILAMENT;
  if (bodyOptionalNum(req.body, req.body_len, "initial_weight", &num, &p, &isNull) && p && !isNull) {
    s.valid |= LS_SPV_INITIAL; s.initial_weight = num;
  } else if ((fil.valid & LS_FILV_WEIGHT) && fil.weight > 0) {
    s.valid |= LS_SPV_INITIAL; s.initial_weight = fil.weight;
  }
  if (bodyOptionalNum(req.body, req.body_len, "spool_weight", &num, &p, &isNull) && p && !isNull && num > 0) {
    s.valid |= LS_SPV_SPOOL_WEIGHT; s.spool_weight = num;
  }
  bool usedP = bodyOptionalNum(req.body, req.body_len, "used_weight", &num, &p, &isNull) && p && !isNull;
  float usedVal = num;
  bool remP = bodyOptionalNum(req.body, req.body_len, "remaining_weight", &num, &p, &isNull) && p && !isNull;
  float remVal = num;
  if (usedP && remP) return err(&w, 422, "", "remaining_weight or used_weight");
  if (usedP) { s.valid |= LS_SPV_USED; s.used_weight = usedVal; }
  else if (remP) {
    if (!(s.valid & LS_SPV_INITIAL)) { s.valid |= LS_SPV_INITIAL; s.initial_weight = remVal; s.valid |= LS_SPV_USED; s.used_weight = 0.0f; }
    else { float u = s.initial_weight - remVal; if (u < 0.0f) u = 0.0f; s.valid |= LS_SPV_USED; s.used_weight = u; }
  } else { s.valid |= LS_SPV_USED; s.used_weight = 0.0f; }
  if (bodyOptionalNum(req.body, req.body_len, "price", &num, &p, &isNull) && p && !isNull) {
    s.valid |= LS_SPV_PRICE; s.price = num;
  }
  char loc[LS_SPOOL_LOCATION_MAX];
  if (bodyOptionalString(req.body, req.body_len, "location", loc, sizeof(loc), nullptr, nullptr))
    snprintf(s.location, sizeof(s.location), "%s", loc);
  char lot[LS_SPOOL_LOT_MAX];
  if (bodyOptionalString(req.body, req.body_len, "lot_nr", lot, sizeof(lot), nullptr, nullptr))
    snprintf(s.lot_nr, sizeof(s.lot_nr), "%s", lot);
  char ts[32];
  if (bodyOptionalString(req.body, req.body_len, "registered", ts, sizeof(ts), nullptr, nullptr))
    s.registered = lsParseIsoTime(ts);
  if (!s.registered) s.registered = nowEpoch();
  if (s.registered) s.valid |= LS_SPV_REGISTERED;
  if (bodyOptionalString(req.body, req.body_len, "first_used", ts, sizeof(ts), nullptr, nullptr)) {
    s.first_used = lsParseIsoTime(ts); if (s.first_used) s.valid |= LS_SPV_FIRST_USED;
  }
  if (bodyOptionalString(req.body, req.body_len, "last_used", ts, sizeof(ts), nullptr, nullptr)) {
    s.last_used = lsParseIsoTime(ts); if (s.last_used) s.valid |= LS_SPV_LAST_USED;
  }
  bool arch = false;
  if (lsBodyBool(req.body, req.body_len, "archived", &arch)) s.archived = arch ? 1 : 0;
  bool cp = false; const char* ctext = "";
  const int cerr = parseCommentBody(req.body, req.body_len, &cp, &ctext);
  if (cerr) return err(&w, cerr == 422 ? 422 : 400, cerr == 422 ? "LS-23" : "", "comment");
  LsParseArgs pa = { &ctx, req.body, req.body_len };
  int cc = applyExtraBody(pa, LS_TYPE_SPOOL, s.extra, w);
  if (cc) return cc;
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  s.id = lsStoreNextSpoolNumber(ctx.store);
  s.rev_seq = seq;
  s.updated_at = nextStamp(0);
  makeUniqueKey(ctx.store, seq, 43u, s.ss_key);
  uint8_t pay[LS_KEY_CHARS + 512];
  memcpy(pay, s.ss_key, LS_KEY_CHARS);
  LsSpoolRec zero = {};
  size_t plen = 0;
  if (!lsPatchEncodeSpool(zero, s, pay + LS_KEY_CHARS, sizeof(pay) - LS_KEY_CHARS, &plen))
    return err(&w, 500, "LS-14", "encode");
  LsCommit c = { LS_ENTRY_NEW_SPOOL_FIELDS, seq, pay, (uint16_t)(LS_KEY_CHARS + plen), true };
  cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  const int slot = lsStoreFindSpoolById(ctx.store, s.id);
  if (slot < 0) return err(&w, 500, "LS-14", "slot");
  (void)lsColdSaveRec(ctx, LS_TYPE_SPOOL, slot, &s);
  cc = applyCommentOnSave(ctx, LS_TYPE_SPOOL, slot, cp, cerr, ctext, w);
  if (cc) return cc;
  if (!cp) (void)lsCommentSet(ctx, LS_TYPE_SPOOL, slot, "");
  emitActiveSpool(ctx, w, slot, s);
  return 201;
}

static float spoolTare(const LsSpoolRec& s, const LsFilamentRec& f, const LsVendorRec& v) {
  if ((s.valid & LS_SPV_SPOOL_WEIGHT) && s.spool_weight > 0) return s.spool_weight;
  if ((f.valid & LS_FILV_SPOOL_WEIGHT) && f.spool_weight > 0) return f.spool_weight;
  if ((v.valid & LS_VENV_EMPTY_SPOOL_WEIGHT) && v.empty_spool_weight > 0) return v.empty_spool_weight;
  return 0.0f;
}

static int routeSpoolMeasure(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w,
                             uint32_t id, int slot, const LsSpoolRec& s) {
  (void)id;
  if (strcmp(req.method, "PUT") != 0 && strcmp(req.method, "POST") != 0) return err(&w, 405, "", "method");
  bool p = false, isNull = false; float gross = 0;
  if (!bodyOptionalNum(req.body, req.body_len, "weight", &gross, &p, &isNull) || !p || isNull)
    return err(&w, 422, "", "weight missing");
  LsFilamentRec f = {}; LsVendorRec v = {};
  const int fs = lsStoreFindFilamentById(ctx.store, s.filament_id);
  if (fs >= 0) {
    (void)lsStoreGetFilament(ctx.store, fs, f);
    const int vs = lsStoreFindVendorById(ctx.store, f.vendor_id);
    if (vs >= 0) (void)lsStoreGetVendor(ctx.store, vs, v);
  }
  const float tare = spoolTare(s, f, v);
  float net = gross - tare;
  if (net < 0.0f) net = 0.0f;
  float initial = (s.valid & LS_SPV_INITIAL) && s.initial_weight > 0 ? s.initial_weight : 0.0f;
  if (initial <= 0.0f) {
    if ((f.valid & LS_FILV_WEIGHT) && f.weight > 0) initial = f.weight;
    else initial = 1000.0f;
  }
  LsSpoolRec before = s, after = s;
  if (net > initial) { initial = net; after.used_weight = 0.0f; }
  else after.used_weight = initial - net;
  after.valid |= LS_SPV_INITIAL | LS_SPV_USED;
  after.initial_weight = initial;
  const uint32_t nowt = nowEpoch();
  const uint32_t now = nowt ? nowt : 1u;
  if (!(after.valid & LS_SPV_FIRST_USED) || after.first_used == 0) {
    after.valid |= LS_SPV_FIRST_USED;
    after.first_used = now;
  }
  after.valid |= LS_SPV_LAST_USED;
  after.last_used = now;
  after.updated_at = nextStamp(before.updated_at);
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  after.rev_seq = seq;
  uint8_t pay[256]; size_t plen = 0;
  if (!lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen)) return err(&w, 500, "LS-14", "patch");
  LsCommit c = { LS_ENTRY_FIELDS, seq, pay, (uint16_t)plen, true };
  const int cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  LsFilVendor fv;
  lsLoadFilVendor(ctx, ctx.store, after.filament_id, fv);
  emitSpoolJson(ctx, w, after, &fv.f, &fv.v, fv.fslot, fv.vslot, (uint32_t)slot, 0, false);
  return 200;
}

static int routeSpoolOne(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const char* rest = req.path + strlen("/api/v1/spool/");
  char seg[24]; size_t si = 0;
  while (rest[si] && rest[si] != '/' && si + 1 < sizeof(seg)) { seg[si] = rest[si]; si++; }
  seg[si] = '\0';
  const uint32_t id = (uint32_t)atol(seg);
  const char* tail = rest + si;
  if (tail[0] == '/' && !strncmp(tail + 1, "tag", 3)) return routeSpoolTag(ctx, req, w, id, tail);
  if (tail[0] == '/' && !strcmp(tail + 1, "use")) return err(&w, 501, "", "not built");
  if (tail[0] == '/' && strcmp(tail + 1, "measure") != 0) return err(&w, 404, "", "unknown route");
  const int slot = lsStoreFindSpoolById(ctx.store, id);
  if (slot < 0) {
    if (!strcmp(req.method, "GET") && ctx.archive_find_id && ctx.archive_read) {
      const int aidx = ctx.archive_find_id(ctx.store, id);
      if (aidx >= 0) return emitArchivedSpool(ctx, w, (uint32_t)aidx);
    }
    return err(&w, 404, "", "spool not found");
  }
  LsSpoolRec s;
  (void)lsStoreGetSpool(ctx.store, slot, s);
  lsColdLoadRec(ctx, LS_TYPE_SPOOL, slot, &s);
  if (tail[0] == '/' && !strcmp(tail + 1, "measure"))
    return routeSpoolMeasure(ctx, req, w, id, slot, s);
  if (!strcmp(req.method, "GET")) return emitActiveSpool(ctx, w, slot, s);
  if (!strcmp(req.method, "DELETE")) return deleteTarget(ctx, LS_TYPE_SPOOL, id, w);
  if (!strcmp(req.method, "PUT") && tail[0] == '\0') {
    return err(&w, 405, "", "method");
  }
  if (!strcmp(req.method, "PATCH")) {
    if (tail[0] == '\0') {
      uint32_t rev = 0;
      if (lsBodyRevSeq(req.body, req.body_len, &rev) && rev < s.rev_seq)
        return err(&w, 409, "LS-19", "spool changed");
      LsSpoolRec before = s, after = s;
      int pe = applySpoolPatchFields(ctx, req, after, w);
      if (pe) return pe;
      bool cp = false; const char* ctext = "";
      const int cerr = parseCommentBody(req.body, req.body_len, &cp, &ctext);
      if (cerr) return err(&w, cerr == 422 ? 422 : 400, cerr == 422 ? "LS-23" : "", "comment");
      after.updated_at = nextStamp(before.updated_at);
      const uint32_t seq = lsStoreNextSeq(ctx.store);
      after.rev_seq = seq;
      uint8_t pay[512]; size_t plen = 0;
      if (!lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen))
        return err(&w, 500, "LS-14", "patch");
      LsCommit c = { LS_ENTRY_FIELDS, seq, pay, (uint16_t)plen, true };
      const int cc = commitEntry(ctx, w, c);
      if (cc) return cc;
      (void)lsColdSaveRec(ctx, LS_TYPE_SPOOL, slot, &after);
      const int ce = applyCommentOnSave(ctx, LS_TYPE_SPOOL, slot, cp, cerr, ctext, w);
      if (ce) return ce;
      LsFilVendor fv;
      lsLoadFilVendor(ctx, ctx.store, after.filament_id, fv);
      emitSpoolJson(ctx, w, after, &fv.f, &fv.v, fv.fslot, fv.vslot, (uint32_t)slot, 0, false);
      return 200;
    }
  }
  return err(&w, 405, "", "method");
}

static int routeSpoolCollection(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  if (!strcmp(req.method, "GET")) return routeSpoolList(ctx, req, w);
  if (!strcmp(req.method, "POST")) return routeSpoolCreate(ctx, req, w);
  return err(&w, 405, "", "method");
}
