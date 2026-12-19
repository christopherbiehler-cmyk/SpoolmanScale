#include "services/local_list_stream.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "services/local_spoolman_json.h"
#include "services/local_spoolman_query.h"

struct LsListStream {
  const LsSpoolmanCtx* ctx;
  LsListKind kind;
  char wantA[LS_FIL_EXTID_MAX];    // filament external_id / vendor name
  char wantB[LS_FIL_ARTICLE_MAX];  // filament article_number
  bool byA, byB;
  uint32_t slot;
  bool first;
  uint8_t phase;  // 0 "[", 1 entries, 2 done
  char* buf;
  size_t buf_size;
  char seen[LS_MAX_ACTIVE_SPOOLS][LS_SPOOL_LOCATION_MAX];
  uint32_t nseen;
};

bool lsListBegin(const LsListBegin& in, LsListStream** out) {
  if (!in.ctx || !in.ctx->store || !in.buf || in.buf_size < 512 || !out) return false;
  LsListStream* s = (LsListStream*)malloc(sizeof(LsListStream));
  if (!s) return false;
  memset(s, 0, sizeof(*s));
  s->ctx = in.ctx;
  s->kind = in.kind;
  const char* q = in.query ? in.query : "";
  if (in.kind == LS_LIST_FILAMENT) {
    s->byA = lsQueryExact(q, "external_id", s->wantA, sizeof(s->wantA));
    s->byB = lsQueryExact(q, "article_number", s->wantB, sizeof(s->wantB));
  } else if (in.kind == LS_LIST_VENDOR) {
    s->byA = lsQueryExact(q, "name", s->wantA, sizeof(s->wantA));
  }
  s->first = true;
  s->buf = in.buf;
  s->buf_size = in.buf_size;
  *out = s;
  return true;
}

static int stepFilament(LsListStream* s, const char** data, size_t* len) {
  for (; s->slot < LS_MAX_FILAMENTS; s->slot++) {
    LsFilamentRec f;
    LsVendorRec v = {};
    if (lsStoreGetFilament(s->ctx->store, (int)s->slot, f) != LS_OK) continue;
    lsColdLoadRec(*s->ctx, LS_TYPE_FILAMENT, (int)s->slot, &f);
    if (s->byA && strcmp(f.external_id, s->wantA) != 0) continue;
    if (s->byB && strcmp(f.article_number, s->wantB) != 0) continue;
    int vslot = -1;
    if (f.vendor_id) {
      vslot = lsStoreFindVendorById(s->ctx->store, f.vendor_id);
      if (vslot >= 0) {
        (void)lsStoreGetVendor(s->ctx->store, vslot, v);
        lsColdLoadRec(*s->ctx, LS_TYPE_VENDOR, vslot, &v);
      }
    }
    const uint32_t fslot = s->slot++;
    Jw w;
    jwInit(&w, s->buf, s->buf_size);
    if (!s->first) jwCh(&w, ',');
    s->first = false;
    LsJsonCtx jc = { s->ctx->store, s->ctx->base_url, nullptr,
                     lsCommentOf(*s->ctx, LS_TYPE_FILAMENT, (int)fslot),
                     vslot >= 0 ? lsCommentOf(*s->ctx, LS_TYPE_VENDOR, vslot) : "" };
    jwFilament(&w, f, vslot >= 0 ? &v : nullptr, &jc);
    if (!w.ok) return 2;
    *data = s->buf;
    *len = w.pos;
    return 0;
  }
  return 1;
}

static int stepVendor(LsListStream* s, const char** data, size_t* len) {
  for (; s->slot < LS_MAX_VENDORS; s->slot++) {
    LsVendorRec v;
    if (lsStoreGetVendor(s->ctx->store, (int)s->slot, v) != LS_OK) continue;
    lsColdLoadRec(*s->ctx, LS_TYPE_VENDOR, (int)s->slot, &v);
    if (s->byA && strcasecmp(v.name, s->wantA) != 0) continue;
    const uint32_t vslot = s->slot++;
    Jw w;
    jwInit(&w, s->buf, s->buf_size);
    if (!s->first) jwCh(&w, ',');
    s->first = false;
    LsJsonCtx jc = { s->ctx->store, s->ctx->base_url, nullptr, nullptr,
                     lsCommentOf(*s->ctx, LS_TYPE_VENDOR, (int)vslot) };
    jwVendor(&w, v, &jc);
    if (!w.ok) return 2;
    *data = s->buf;
    *len = w.pos;
    return 0;
  }
  return 1;
}

static int stepLocation(LsListStream* s, const char** data, size_t* len) {
  for (; s->slot < LS_MAX_ACTIVE_SPOOLS; s->slot++) {
    LsSpoolRec sp;
    if (lsStoreGetSpool(s->ctx->store, (int)s->slot, sp) != LS_OK) continue;
    if (!sp.location[0]) continue;
    bool dup = false;
    for (uint32_t j = 0; j < s->nseen; j++) if (!strcmp(s->seen[j], sp.location)) { dup = true; break; }
    if (dup) continue;
    snprintf(s->seen[s->nseen++], LS_SPOOL_LOCATION_MAX, "%s", sp.location);
    s->slot++;
    Jw w;
    jwInit(&w, s->buf, s->buf_size);
    if (!s->first) jwCh(&w, ',');
    s->first = false;
    jwStr(&w, sp.location);
    if (!w.ok) return 2;
    *data = s->buf;
    *len = w.pos;
    return 0;
  }
  return 1;
}

int lsListStep(LsListStream* s, const char** data, size_t* len) {
  if (!s) return 1;
  if (s->phase == 0) { s->phase = 1; *data = "["; *len = 1; return 0; }
  if (s->phase == 1) {
    const int r = s->kind == LS_LIST_FILAMENT ? stepFilament(s, data, len)
                : s->kind == LS_LIST_VENDOR   ? stepVendor(s, data, len)
                                              : stepLocation(s, data, len);
    if (r == 0) return 0;
    s->phase = 2;
    if (r == 2) return 2;
    *data = "]";
    *len = 1;
    return 0;
  }
  return 1;
}

void lsListEnd(LsListStream* s) { free(s); }
