#include "services/local_spoolman_stream.h"

#include <stdlib.h>
#include <string.h>

#include "services/local_spoolman_json.h"
#include "services/local_spoolman_query.h"

struct LsSpoolmanListStream {
  const LsSpoolmanCtx* ctx;
  bool arch, hasTag, hasKey, desc;
  char tag[80];
  char wantKey[LS_KEY_CHARS + 8];
  int limit;
  int emitted;
  uint32_t lastId;
  uint32_t slot;
  bool first;
  uint8_t phase;  // 0 "[", 1 slots, 2 done
  char* buf;
  size_t buf_size;
};

bool lsSpoolmanListBegin(const LsSpoolmanListBegin& in, LsSpoolmanListStream** out) {
  if (!in.ctx || !in.ctx->store || !in.buf || in.buf_size < 512 || !out) return false;
  LsSpoolmanListStream* s = (LsSpoolmanListStream*)malloc(sizeof(LsSpoolmanListStream));
  if (!s) return false;
  memset(s, 0, sizeof(*s));
  s->ctx = in.ctx;
  const char* q = in.query ? in.query : "";
  s->arch = lsQueryAllowArchived(q);
  s->hasTag = lsQueryCopy(q, "tag", s->tag, sizeof(s->tag));
  s->hasKey = lsQueryExact(q, "extra.ss_key", s->wantKey, sizeof(s->wantKey));
  char sort[16] = "";
  (void)lsQueryCopy(q, "sort", sort, sizeof(sort));
  char lim[16] = "";
  s->limit = lsQueryCopy(q, "limit", lim, sizeof(lim)) ? atoi(lim) : 0;
  s->desc = strcmp(sort, "id:desc") == 0;
  s->lastId = 0xFFFFFFFFu;
  s->first = true;
  s->buf = in.buf;
  s->buf_size = in.buf_size;
  *out = s;
  return true;
}

static bool spoolListEmit(LsSpoolmanListStream* s, const LsSpoolRec& sp, const char** data, size_t* len) {
  LsFilamentRec f = {}; LsVendorRec v = {};
  lsLookupFilamentVendor(s->ctx->store, sp.filament_id, &f, &v);
  Jw w;
  jwInit(&w, s->buf, s->buf_size);
  if (!s->first) jwCh(&w, ',');
  s->first = false;
  jwSpool(&w, sp, f.id ? &f : nullptr, v.id ? &v : nullptr, s->ctx->base_url);
  if (!w.ok) return false;
  *data = s->buf;
  *len = w.pos;
  return true;
}

int lsSpoolmanListStep(LsSpoolmanListStream* s, const char** data, size_t* len) {
  if (!s) return 1;
  if (s->phase == 0) { s->phase = 1; *data = "["; *len = 1; return 0; }
  if (s->phase == 1) {
    if (s->limit > 0 && s->emitted >= s->limit) { s->phase = 2; *data = "]"; *len = 1; return 0; }
    int bestSlot = -1;
    uint32_t bestId = 0;
    for (uint32_t i = s->desc ? 0u : s->slot; i < LS_MAX_ACTIVE_SPOOLS; i++) {
      LsSpoolRec sp;
      if (lsStoreGetSpool(s->ctx->store, (int)i, sp) != LS_OK) continue;
      if (!s->arch && sp.archived) continue;
      if (s->hasTag && !lsSpoolHasTag(sp, s->tag)) continue;
      if (s->hasKey && strncmp(sp.ss_key, s->wantKey, LS_KEY_CHARS) != 0) continue;
      if (!s->desc) {
        s->slot = i + 1;
        s->emitted++;
        if (!spoolListEmit(s, sp, data, len)) { s->phase = 2; return 2; }
        return 0;
      }
      if (sp.id < s->lastId && (bestSlot < 0 || sp.id > bestId)) { bestSlot = (int)i; bestId = sp.id; }
    }
    if (s->desc && bestSlot >= 0) {
      LsSpoolRec best;
      if (lsStoreGetSpool(s->ctx->store, bestSlot, best) == LS_OK) {
        s->emitted++;
        s->lastId = bestId;
        if (!spoolListEmit(s, best, data, len)) { s->phase = 2; return 2; }
        return 0;
      }
    }
    s->phase = 2;
    *data = "]";
    *len = 1;
    return 0;
  }
  return 1;
}

void lsSpoolmanListEnd(LsSpoolmanListStream* s) { free(s); }
