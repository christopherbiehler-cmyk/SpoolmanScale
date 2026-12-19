// Health, info, location, tag scan, external catalog and dispatch table.

static int routeHealth(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  (void)ctx; (void)req;
  jwRaw(&w, "{}");
  return 200;
}

static int routeInfo(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  (void)ctx; (void)req;
  jwRaw(&w, "{\"version\":\"0.27.1\",\"server\":{\"name\":\"SpoolmanScale\",\"version\":\"0.27.1\"}}");
  return 200;
}

static int routeLocation(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  (void)req;
  jwCh(&w, '[');
  bool first = true;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(ctx.store, (int)i, s) != LS_OK || !s.location[0]) continue;
    bool dup = false;
    for (uint32_t j = 0; j < i; j++) {
      LsSpoolRec o;
      if (lsStoreGetSpool(ctx.store, (int)j, o) == LS_OK && !strcmp(o.location, s.location)) {
        dup = true; break;
      }
    }
    if (dup) continue;
    if (!first) jwCh(&w, ',');
    first = false;
    jwStr(&w, s.location);
  }
  jwCh(&w, ']');
  return 200;
}

static int routeTagReader(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  (void)ctx; (void)req;
  jwRaw(&w, "[]");
  return 200;
}

static int routeTagScan(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  char uid[LS_TAG_UID_CHARS];
  if (!lsBodyStrDecoded(req.body, req.body_len, "uid", uid, sizeof(uid)) || !uid[0])
    return err(&w, 422, "", "uid missing");
  uint8_t packed[LS_UID_PACK_BYTES];
  if (!lsUidPack(uid, packed)) return err(&w, 422, "", "bad uid");
  uint8_t otype = 0; uint32_t oid = 0;
  const bool found = lsStoreTagOwner(ctx.store, uid, &otype, &oid);
  if (found && otype == LS_TYPE_FILAMENT) {
    jwCh(&w, '{');
    jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwRaw(&w, "null"); jwCh(&w, ',');
    jwStr(&w, "matched_filament_id"); jwCh(&w, ':'); jwU(&w, oid);
    jwCh(&w, '}');
    return 200;
  }
  if (found && otype == LS_TYPE_SPOOL) {
    const int slot = lsStoreFindSpoolById(ctx.store, oid);
    if (slot >= 0) {
      LsSpoolRec s;
      (void)lsStoreGetSpool(ctx.store, slot, s);
      lsColdLoadRec(ctx, LS_TYPE_SPOOL, slot, &s);
      jwCh(&w, '{');
      jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwU(&w, oid); jwCh(&w, ',');
      jwStr(&w, "spool"); jwCh(&w, ':');
      emitActiveSpool(ctx, w, slot, s);
      jwCh(&w, '}');
      return 200;
    }
    if (ctx.archive_find_id && ctx.archive_read) {
      const int aidx = ctx.archive_find_id(ctx.store, oid);
      if (aidx >= 0) {
        LsSpoolRec s = {}; LsFilamentRec f = {}; LsVendorRec v = {};
        if (ctx.archive_read(ctx.store, (uint32_t)aidx, &s, &f, &v)) {
          s.archived = 1;
          jwCh(&w, '{');
          jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwU(&w, oid); jwCh(&w, ',');
          jwStr(&w, "spool"); jwCh(&w, ':');
          emitSpoolJson(ctx, w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, -1, -1,
                        0xFFFFFFFFu, (uint32_t)aidx, true);
          jwCh(&w, '}');
          return 200;
        }
      }
    }
  }
  jwCh(&w, '{');
  jwStr(&w, "matched_spool_id"); jwCh(&w, ':'); jwRaw(&w, "null");
  jwCh(&w, '}');
  return 200;
}

static int routeExternal(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, Jw& w) {
  const char* rest = req.path + strlen("/api/v1/external/");
  int st = 404;
  if (!strcmp(rest, "manufacturer")) {
    st = lsCatalogIndexJson(ctx.catalog, w.buf, w.cap);
  } else if (!strcmp(rest, "filament")) {
    char maker[72] = "", material[40] = "";
    (void)lsQPlain(req.query, "manufacturer", maker, sizeof(maker));
    (void)lsQPlain(req.query, "material", material, sizeof(material));
    st = lsCatalogListJson(ctx.catalog, maker, material, w.buf, w.cap);
  } else {
    return err(&w, 404, "", "not built");
  }
  if (st == 404) return err(&w, 404, "LS-10", "catalog missing");
  if (st == 422) return err(&w, 422, "LS-11", "catalog damaged");
  if (st == 200) { w.pos = strlen(w.buf); w.ok = true; }
  return st;
}

// The dispatch table: method, path prefix (or exact path), handler.
typedef int (*LsRouteFn)(const LsSpoolmanCtx&, const LsSpoolmanReq&, Jw&);

struct LsRoute {
  const char* method;
  const char* path;
  bool exact;
  LsRouteFn fn;
};

static bool routePathMatches(const LsRoute& r, const char* path) {
  if (r.exact) return strcmp(path, r.path) == 0;
  const size_t n = strlen(r.path);
  if (strncmp(path, r.path, n) != 0) return false;
  if (n > 0 && r.path[n - 1] == '/') return true;
  return path[n] == '\0' || path[n] == '/';
}

static const LsRoute ROUTES[] = {
  { "GET", "/api/v1/health", true, routeHealth },
  { "GET", "/api/v1/info", true, routeInfo },
  { "GET", "/api/v1/setting", false, routeSettingsRoot },
  { "POST", "/api/v1/setting/", false, routeSettingsRoot },
  { "PUT", "/api/v1/setting/", false, routeSettingsRoot },
  { "GET", "/api/v1/field/", false, routeField },
  { "POST", "/api/v1/field/", false, routeField },
  { "PUT", "/api/v1/field/", false, routeField },
  { "DELETE", "/api/v1/field/", false, routeField },
  { "GET", "/api/v1/location", true, routeLocation },
  { "GET", "/api/v1/tag/reader", true, routeTagReader },
  { "POST", "/api/v1/tag/scan", true, routeTagScan },
  { "GET", "/api/v1/vendor", true, routeVendorCollection },
  { "POST", "/api/v1/vendor", true, routeVendorCollection },
  { "GET", "/api/v1/vendor/", false, routeVendorOne },
  { "PATCH", "/api/v1/vendor/", false, routeVendorOne },
  { "DELETE", "/api/v1/vendor/", false, routeVendorOne },
  { "GET", "/api/v1/filament", true, routeFilamentCollection },
  { "POST", "/api/v1/filament", true, routeFilamentCollection },
  { "GET", "/api/v1/filament/", false, routeFilamentOne },
  { "PATCH", "/api/v1/filament/", false, routeFilamentOne },
  { "DELETE", "/api/v1/filament/", false, routeFilamentOne },
  { "PUT", "/api/v1/filament/", false, routeFilamentOne },
  { "POST", "/api/v1/filament/", false, routeFilamentOne },
  { "GET", "/api/v1/spool", true, routeSpoolCollection },
  { "POST", "/api/v1/spool", true, routeSpoolCollection },
  { "GET", "/api/v1/spool/", false, routeSpoolOne },
  { "PATCH", "/api/v1/spool/", false, routeSpoolOne },
  { "DELETE", "/api/v1/spool/", false, routeSpoolOne },
  { "PUT", "/api/v1/spool/", false, routeSpoolOne },
  { "POST", "/api/v1/spool/", false, routeSpoolOne },
  { "GET", "/api/v1/external/", false, routeExternal },
};
