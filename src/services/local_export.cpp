#include "services/local_export.h"

#include <stdio.h>
#include <string.h>

#include "services/local_spoolman_json.h"

static bool sinkStr(LsExportSink sink, void* ctx, const char* s) {
  return sink(ctx, s, strlen(s));
}

static bool writeRecord(Jw* w, LsExportSink sink, void* ctx) {
  if (!w->ok) return false;
  return sink(ctx, w->buf, w->pos);
}

static void lookupFil(const LsStore* st, uint32_t id, LsFilamentRec* f, LsVendorRec* v) {
  *f = {};
  *v = {};
  const int fs = lsStoreFindFilamentById(st, id);
  if (fs < 0) return;
  (void)lsStoreGetFilament(st, fs, *f);
  const int vs = lsStoreFindVendorById(st, f->vendor_id);
  if (vs >= 0) (void)lsStoreGetVendor(st, vs, *v);
}

bool lsExportWrite(const LsStore* st, const LsExportOut& out) {
  const uint32_t exported_at = out.exported_at;
  char* buf = out.buf;
  const size_t buf_size = out.buf_size;
  LsExportSink sink = out.sink;
  void* ctx = out.ctx;
  if (!st || !buf || buf_size < 1024 || !sink) return false;
  char head[220];
  snprintf(head, sizeof(head),
           "{\"format_version\":%u,\"exported_at\":%u,\"inventory_id\":\"%s\","
           "\"vendors\":[",
           (unsigned)LS_FORMAT_VERSION, (unsigned)exported_at, st->inventory_id);
  if (!sinkStr(sink, ctx, head)) return false;

  bool first = true;
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
    LsVendorRec r;
    if (lsStoreGetVendor(st, (int)i, r) != LS_OK) continue;
    Jw w; jwInit(&w, buf, buf_size); jwVendor(&w, r);
    if (!w.ok) return false;
    if (!first && !sinkStr(sink, ctx, ",")) return false;
    first = false;
    if (!writeRecord(&w, sink, ctx)) return false;
  }
  if (!sinkStr(sink, ctx, "],\"filaments\":[")) return false;
  first = true;
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
    LsFilamentRec f;
    if (lsStoreGetFilament(st, (int)i, f) != LS_OK) continue;
    LsVendorRec v = {};
    const int vs = lsStoreFindVendorById(st, f.vendor_id);
    if (vs >= 0) (void)lsStoreGetVendor(st, vs, v);
    Jw w; jwInit(&w, buf, buf_size); jwFilament(&w, f, vs >= 0 ? &v : nullptr);
    if (!w.ok) return false;
    if (!first && !sinkStr(sink, ctx, ",")) return false;
    first = false;
    if (!writeRecord(&w, sink, ctx)) return false;
  }
  if (!sinkStr(sink, ctx, "],\"spools\":[")) return false;
  first = true;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(st, (int)i, s) != LS_OK) continue;
    LsFilamentRec f; LsVendorRec v;
    lookupFil(st, s.filament_id, &f, &v);
    Jw w; jwInit(&w, buf, buf_size);
    jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, nullptr);
    if (!w.ok) return false;
    if (!first && !sinkStr(sink, ctx, ",")) return false;
    first = false;
    if (!writeRecord(&w, sink, ctx)) return false;
  }
  if (!sinkStr(sink, ctx, "],\"field_definitions\":[")) return false;
  first = true;
  for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
    LsFieldDef fd;
    if (lsStoreGetFieldDef(st, (int)i, fd) != LS_OK) continue;
    Jw w; jwInit(&w, buf, buf_size);
    jwCh(&w, '{');
    jwStr(&w, "id"); jwCh(&w, ':'); jwU(&w, fd.id); jwCh(&w, ',');
    jwStr(&w, "target"); jwCh(&w, ':');
    jwStr(&w, fd.target == LS_TYPE_FILAMENT ? "filament" : fd.target == LS_TYPE_VENDOR ? "vendor" : "spool");
    jwCh(&w, ',');
    jwStr(&w, "key"); jwCh(&w, ':'); jwStr(&w, fd.key); jwCh(&w, ',');
    jwStr(&w, "name"); jwCh(&w, ':'); jwStr(&w, fd.name); jwCh(&w, ',');
    jwStr(&w, "field_type"); jwCh(&w, ':');
    jwStr(&w, fd.field_type == LS_FT_INT ? "int" : fd.field_type == LS_FT_FLOAT ? "float" :
                fd.field_type == LS_FT_BOOL ? "bool" : "text");
    jwCh(&w, ',');
    jwStr(&w, "default_value"); jwCh(&w, ':'); jwStr(&w, fd.default_value);
    jwCh(&w, '}');
    if (!w.ok) return false;
    if (!first && !sinkStr(sink, ctx, ",")) return false;
    first = false;
    if (!writeRecord(&w, sink, ctx)) return false;
  }
  if (!sinkStr(sink, ctx, "],\"archive\":[") ) return false;
  if (out.archive && !out.archive(out.arch_ctx, sink, ctx)) return false;
  if (!sinkStr(sink, ctx, "],\"history\":[")) return false;
  if (out.history && !out.history(out.hist_ctx, sink, ctx)) return false;
  return sinkStr(sink, ctx, "]}");
}
