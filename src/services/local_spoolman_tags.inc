// Native tags routes (common tag table) for spools and filaments.

struct LsTagCmd {
  uint8_t op;
  const char* uid;
  uint8_t owner_type;
  uint32_t owner_id;
  const char* format;
  uint32_t added;
};

static void tagPutU32(uint8_t* p, uint32_t v) {
  p[0] = (uint8_t)(v & 0xFF); p[1] = (uint8_t)((v >> 8) & 0xFF);
  p[2] = (uint8_t)((v >> 16) & 0xFF); p[3] = (uint8_t)((v >> 24) & 0xFF);
}

static size_t buildTagPayload(const LsTagCmd& cmd, uint8_t* out, size_t cap) {
  uint8_t packed[LS_UID_PACK_BYTES];
  const uint8_t ulen = lsUidPack(cmd.uid, packed);
  const size_t flen = cmd.format ? strlen(cmd.format) : 0;
  if (!ulen || flen > LS_TAG_FORMAT_MAX || cap < 28 + flen) return 0;
  memset(out, 0, 28 + flen);
  out[0] = cmd.op;
  out[1] = ulen;
  memcpy(out + 2, packed, ulen);
  out[18] = cmd.owner_type;
  tagPutU32(out + 19, cmd.owner_id);
  tagPutU32(out + 23, cmd.added);
  out[27] = (uint8_t)flen;
  if (flen) memcpy(out + 28, cmd.format, flen);
  return 28 + flen;
}

static void jwOwnerTags(Jw& w, const LsStore* store, uint8_t owner_type, uint32_t owner_id) {
  jwCh(&w, '[');
  bool first = true;
  uint16_t idx = 0;
  LsTagRec t;
  while (lsStoreTagGetForOwner(store, owner_type, owner_id, idx, t)) {
    char uid[LS_UID_CHARS_MAX + 1u];
    lsUidUnpack(t.uid, t.uid_len, uid, sizeof(uid));
    if (!first) jwCh(&w, ',');
    first = false;
    jwCh(&w, '{');
    jwStr(&w, "uid"); jwCh(&w, ':'); jwStr(&w, uid); jwCh(&w, ',');
    jwStr(&w, "format"); jwCh(&w, ':'); jwStr(&w, t.format); jwCh(&w, ',');
    jwStr(&w, "added"); jwCh(&w, ':'); jwDate(&w, t.added);
    jwCh(&w, '}');
    idx++;
  }
  jwCh(&w, ']');
}

static int tagConflict(Jw& w, uint8_t owner_type, uint32_t owner_id) {
  jwCh(&w, '{');
  jwStr(&w, "message"); jwCh(&w, ':');
  char m[96];
  snprintf(m, sizeof(m), "Tag is already linked to %s %u",
           owner_type == LS_TYPE_FILAMENT ? "filament" : "spool", (unsigned)owner_id);
  jwStr(&w, m); jwCh(&w, ',');
  if (owner_type == LS_TYPE_FILAMENT) {
    jwStr(&w, "filament_id"); jwCh(&w, ':'); jwU(&w, owner_id);
  } else {
    jwStr(&w, "spool_id"); jwCh(&w, ':'); jwU(&w, owner_id);
  }
  jwCh(&w, '}');
  return 409;
}

static int emitTagOwner(const LsSpoolmanCtx& ctx, Jw& w, uint8_t owner_type, uint32_t id) {
  if (owner_type == LS_TYPE_SPOOL) {
    const int slot = lsStoreFindSpoolById(ctx.store, id);
    if (slot < 0) return err(&w, 404, "", "spool not found");
    LsSpoolRec s;
    (void)lsStoreGetSpool(ctx.store, slot, s);
    lsColdLoadRec(ctx, LS_TYPE_SPOOL, slot, &s);
    LsFilVendor fv;
    lsLoadFilVendor(ctx, ctx.store, s.filament_id, fv);
    emitSpoolJson(ctx, w, s, &fv.f, &fv.v, fv.fslot, fv.vslot, (uint32_t)slot, 0, false);
    return 200;
  }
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
  emitFilamentJson(ctx, w, f, vslot >= 0 ? &v : nullptr, slot, vslot);
  return 200;
}

static int routeTagOwner(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w,
                         uint8_t owner_type, uint32_t id, const char* tail) {
  const bool is_tag = !strcmp(tail, "/tag") || !strcmp(tail, "/tag/");
  if (is_tag && !strcmp(req.method, "GET")) {
    jwOwnerTags(w, ctx.store, owner_type, id);
    return 200;
  }
  if (is_tag && (!strcmp(req.method, "POST") || !strcmp(req.method, "PUT"))) {
    if (owner_type == LS_TYPE_SPOOL && lsStoreFindSpoolById(ctx.store, id) < 0)
      return err(&w, 404, "", "spool not found");
    if (owner_type == LS_TYPE_FILAMENT && lsStoreFindFilamentById(ctx.store, id) < 0)
      return err(&w, 404, "", "filament not found");
    char uid[LS_TAG_UID_CHARS];
    if (!lsBodyStrDecoded(req.body, req.body_len, "uid", uid, sizeof(uid)) || !uid[0])
      return err(&w, 422, "", "uid missing");
    uint8_t packed[LS_UID_PACK_BYTES];
    if (!lsUidPack(uid, packed)) return err(&w, 422, "", "bad uid");
    char fmt[LS_TAG_FORMAT_MAX + 1u] = "ntag";
    bool present = false, nnull = false;
    char fb[48];
    if (bodyOptionalString(req.body, req.body_len, "format", fb, sizeof(fb), &present, &nnull) &&
        present && !nnull && fb[0]) {
      if (strlen(fb) > LS_TAG_FORMAT_MAX) return err(&w, 422, "", "format too long");
      snprintf(fmt, sizeof(fmt), "%s", fb);
    }
    uint8_t otype = 0; uint32_t oid = 0;
    if (lsStoreTagOwner(ctx.store, uid, &otype, &oid)) {
      if (otype != owner_type || oid != id) return tagConflict(w, otype, oid);
      const int ti = lsStoreFindTag(ctx.store, uid);
      if (ti >= 0 && !strcmp(ctx.store->tags[ti].format, fmt)) {
        return emitTagOwner(ctx, w, owner_type, id);
      }
    } else if (lsStoreTagCount(ctx.store) >= LS_MAX_TAGS) {
      return err(&w, 422, "LS-09", "tag table full");
    }
    const uint32_t seq = lsStoreNextSeq(ctx.store);
    LsTagCmd cmd = { 1, uid, owner_type, id, fmt, nowEpoch() };
    uint8_t pay[64];
    const size_t plen = buildTagPayload(cmd, pay, sizeof(pay));
    if (!plen) return err(&w, 422, "LS-09", "tag table full");
    LsCommit c = { LS_ENTRY_TAG, seq, pay, (uint16_t)plen, true };
    const int cc = commitEntry(ctx, w, c);
    if (cc) return cc;
    return emitTagOwner(ctx, w, owner_type, id);
  }
  if (tail[0] == '/' && !strncmp(tail + 1, "tag/", 4) && !strcmp(req.method, "DELETE")) {
    const char* uid = tail + 5;
    uint8_t packed[LS_UID_PACK_BYTES];
    if (!lsUidPack(uid, packed)) return err(&w, 422, "", "bad uid");
    uint8_t otype = 0; uint32_t oid = 0;
    if (!lsStoreTagOwner(ctx.store, uid, &otype, &oid) || otype != owner_type || oid != id)
      return err(&w, 404, "", "tag not linked");
    const uint32_t seq = lsStoreNextSeq(ctx.store);
    char uidn[LS_TAG_UID_CHARS];
    lsUidNormalize(uid, uidn, sizeof(uidn));
    LsTagCmd cmd = { 2, uidn, owner_type, id, "", 0 };
    uint8_t pay[64];
    const size_t plen = buildTagPayload(cmd, pay, sizeof(pay));
    if (!plen) return err(&w, 422, "", "bad uid");
    LsCommit c = { LS_ENTRY_TAG, seq, pay, (uint16_t)plen, true };
    const int cc = commitEntry(ctx, w, c);
    if (cc) return cc;
    jwRaw(&w, "{}");
    return 200;
  }
  return err(&w, 405, "", "method");
}

static int routeFilamentTag(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w,
                            uint32_t id, const char* tail) {
  return routeTagOwner(ctx, req, w, LS_TYPE_FILAMENT, id, tail);
}

static int routeSpoolTag(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w,
                         uint32_t id, const char* tail) {
  return routeTagOwner(ctx, req, w, LS_TYPE_SPOOL, id, tail);
}
