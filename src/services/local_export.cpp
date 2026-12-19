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

static const char* expComment(const LsExportOut& out, uint8_t type, int slot) {
  return (out.comment_get && slot >= 0) ? out.comment_get(out.cold_ctx, type, slot) : "";
}

static bool exportVendors(const LsStore* st, const LsExportOut& out, bool* first) {
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
    LsVendorRec r;
    if (lsStoreGetVendor(st, (int)i, r) != LS_OK) continue;
    if (out.cold_load) (void)out.cold_load(out.cold_ctx, LS_TYPE_VENDOR, (int)i, &r);
    LsJsonCtx jc = { st, nullptr, nullptr, nullptr, expComment(out, LS_TYPE_VENDOR, (int)i) };
    Jw w; jwInit(&w, out.buf, out.buf_size); jwVendor(&w, r, &jc);
    if (!w.ok) return false;
    if (!*first && !sinkStr(out.sink, out.ctx, ",")) return false;
    *first = false;
    if (!writeRecord(&w, out.sink, out.ctx)) return false;
  }
  return true;
}

static bool exportFilaments(const LsStore* st, const LsExportOut& out, bool* first) {
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
    LsFilamentRec f;
    if (lsStoreGetFilament(st, (int)i, f) != LS_OK) continue;
    if (out.cold_load) (void)out.cold_load(out.cold_ctx, LS_TYPE_FILAMENT, (int)i, &f);
    LsVendorRec v = {};
    int vs = lsStoreFindVendorById(st, f.vendor_id);
    if (vs >= 0) {
      (void)lsStoreGetVendor(st, vs, v);
      if (out.cold_load) (void)out.cold_load(out.cold_ctx, LS_TYPE_VENDOR, vs, &v);
    }
    LsJsonCtx jc = { st, nullptr, nullptr, expComment(out, LS_TYPE_FILAMENT, (int)i),
                     vs >= 0 ? expComment(out, LS_TYPE_VENDOR, vs) : "" };
    Jw w; jwInit(&w, out.buf, out.buf_size); jwFilament(&w, f, vs >= 0 ? &v : nullptr, &jc);
    if (!w.ok) return false;
    if (!*first && !sinkStr(out.sink, out.ctx, ",")) return false;
    *first = false;
    if (!writeRecord(&w, out.sink, out.ctx)) return false;
  }
  return true;
}

static bool exportSpools(const LsStore* st, const LsExportOut& out, bool* first) {
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(st, (int)i, s) != LS_OK) continue;
    if (out.cold_load) (void)out.cold_load(out.cold_ctx, LS_TYPE_SPOOL, (int)i, &s);
    LsFilamentRec f = {}; LsVendorRec v = {};
    int fslot = lsStoreFindFilamentById(st, s.filament_id);
    int vslot = -1;
    if (fslot >= 0) {
      (void)lsStoreGetFilament(st, fslot, f);
      vslot = lsStoreFindVendorById(st, f.vendor_id);
      if (vslot >= 0) (void)lsStoreGetVendor(st, vslot, v);
    }
    if (fslot >= 0 && out.cold_load) (void)out.cold_load(out.cold_ctx, LS_TYPE_FILAMENT, fslot, &f);
    if (vslot >= 0 && out.cold_load) (void)out.cold_load(out.cold_ctx, LS_TYPE_VENDOR, vslot, &v);
    LsJsonCtx jc = { st, nullptr, expComment(out, LS_TYPE_SPOOL, (int)i),
                     fslot >= 0 ? expComment(out, LS_TYPE_FILAMENT, fslot) : "",
                     vslot >= 0 ? expComment(out, LS_TYPE_VENDOR, vslot) : "" };
    Jw w; jwInit(&w, out.buf, out.buf_size);
    jwSpool(&w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, &jc);
    if (!w.ok) return false;
    if (!*first && !sinkStr(out.sink, out.ctx, ",")) return false;
    *first = false;
    if (!writeRecord(&w, out.sink, out.ctx)) return false;
  }
  return true;
}

static bool exportFieldDefs(const LsStore* st, const LsExportOut& out, bool* first) {
  for (uint32_t i = 0; i < LS_MAX_FIELD_DEFS; i++) {
    LsFieldDef fd;
    if (lsStoreGetFieldDef(st, (int)i, fd) != LS_OK) continue;
    Jw w; jwInit(&w, out.buf, out.buf_size); jwFieldDef(&w, fd);
    if (!w.ok) return false;
    if (!*first && !sinkStr(out.sink, out.ctx, ",")) return false;
    *first = false;
    if (!writeRecord(&w, out.sink, out.ctx)) return false;
  }
  return true;
}

bool lsExportWrite(const LsStore* st, const LsExportOut& out) {
  char* buf = out.buf;
  if (!st || !buf || out.buf_size < 1024 || !out.sink) return false;
  char head[220];
  snprintf(head, sizeof(head),
           "{\"format_version\":%u,\"exported_at\":%u,\"inventory_id\":\"%s\","
           "\"vendors\":[",
           (unsigned)LS_FORMAT_VERSION, (unsigned)out.exported_at, st->inventory_id);
  if (!sinkStr(out.sink, out.ctx, head)) return false;
  bool first = true;
  if (!exportVendors(st, out, &first)) return false;
  if (!sinkStr(out.sink, out.ctx, "],\"filaments\":[")) return false;
  first = true;
  if (!exportFilaments(st, out, &first)) return false;
  if (!sinkStr(out.sink, out.ctx, "],\"spools\":[")) return false;
  first = true;
  if (!exportSpools(st, out, &first)) return false;
  if (!sinkStr(out.sink, out.ctx, "],\"field_definitions\":[")) return false;
  first = true;
  if (!exportFieldDefs(st, out, &first)) return false;
  if (!sinkStr(out.sink, out.ctx, "],\"archive\":[")) return false;
  if (out.archive && !out.archive(out.arch_ctx, out.sink, out.ctx)) return false;
  if (!sinkStr(out.sink, out.ctx, "],\"history\":[")) return false;
  if (out.history && !out.history(out.hist_ctx, out.sink, out.ctx)) return false;
  return sinkStr(out.sink, out.ctx, "]}");
}
