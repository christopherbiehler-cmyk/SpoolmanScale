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
  uint8_t phase;  // 0 "[", 1 active/desc, 2 archive slots, 3 done
  uint32_t arch_slot;
  size_t out_len;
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

static bool streamPathMatch(const LsSpoolmanListStream* s, const char* key, const char* tag,
                            uint32_t id) {
  if (s->hasKey && strncmp(key, s->wantKey, LS_KEY_CHARS) != 0) return false;
  if (s->hasTag) {
    uint8_t ot = 0; uint32_t oi = 0;
    if (!lsStoreTagOwner(s->ctx->store, s->tag, &ot, &oi)) return false;
    if (ot != LS_TYPE_SPOOL || oi != id) return false;
  }
  (void)tag;
  return true;
}

struct LsStreamRec {
  const LsSpoolRec* sp;
  const LsFilamentRec* f;
  const LsVendorRec* v;
  int fslot;
  int vslot;
  uint32_t spoolSlot;
  uint32_t archSlot;
  bool archived;
};

static bool spoolListEmitRec(LsSpoolmanListStream* s, const LsStreamRec& r) {
  const LsSpoolRec& sp = *r.sp;
  const LsFilamentRec* f = r.f;
  const LsVendorRec* v = r.v;
  const int fslot = r.fslot;
  const int vslot = r.vslot;
  const uint32_t spoolSlot = r.spoolSlot;
  const uint32_t archSlot = r.archSlot;
  const bool archived = r.archived;
  Jw w;
  jwInit(&w, s->buf, s->buf_size);
  if (!s->first) jwCh(&w, ',');
  s->first = false;
  const bool fromArchive = archived && spoolSlot == 0xFFFFFFFFu;
  const char* cs = fromArchive
      ? (s->ctx->archive_comment_get ? s->ctx->archive_comment_get(s->ctx->cold_ctx, archSlot, 0) : "")
      : lsCommentOf(*s->ctx, LS_TYPE_SPOOL, (int)spoolSlot);
  const char* cf = fromArchive
      ? (s->ctx->archive_comment_get ? s->ctx->archive_comment_get(s->ctx->cold_ctx, archSlot, 1) : "")
      : (f && fslot >= 0 ? lsCommentOf(*s->ctx, LS_TYPE_FILAMENT, fslot) : "");
  const char* cv = fromArchive
      ? (s->ctx->archive_comment_get ? s->ctx->archive_comment_get(s->ctx->cold_ctx, archSlot, 2) : "")
      : (v && vslot >= 0 ? lsCommentOf(*s->ctx, LS_TYPE_VENDOR, vslot) : "");
  LsJsonCtx jc = { s->ctx->store, s->ctx->base_url, cs, cf, cv };
  jwSpool(&w, sp, f && f->id ? f : nullptr, v && v->id ? v : nullptr, &jc);
  if (!w.ok) return false;
  s->out_len = w.pos;
  return true;
}

static bool spoolListEmitActive(LsSpoolmanListStream* s, uint32_t slot, const LsSpoolRec& sp) {
  LsFilamentRec f = {}; LsVendorRec v = {};
  int fslot = -1, vslot = -1;
  fslot = lsStoreFindFilamentById(s->ctx->store, sp.filament_id);
  if (fslot >= 0) {
    (void)lsStoreGetFilament(s->ctx->store, fslot, f);
    lsFilamentColdLoad(*s->ctx, s->ctx->store, fslot, f);
    vslot = lsStoreFindVendorById(s->ctx->store, f.vendor_id);
    if (vslot >= 0) {
      (void)lsStoreGetVendor(s->ctx->store, vslot, v);
      lsVendorColdLoad(*s->ctx, s->ctx->store, vslot, v);
    }
  }
  LsStreamRec r = { &sp, &f, &v, fslot, vslot, slot, 0, sp.archived != 0 };
  return spoolListEmitRec(s, r);
}

static bool spoolListEmitArchive(LsSpoolmanListStream* s, uint32_t aidx) {
  if (!s->ctx->archive_read) return false;
  LsSpoolRec sp = {}; LsFilamentRec f = {}; LsVendorRec v = {};
  if (!s->ctx->archive_read(s->ctx->store, aidx, &sp, &f, &v)) return false;
  sp.archived = 1;
  LsStreamRec r = { &sp, &f, &v, -1, -1, 0xFFFFFFFFu, aidx, true };
  return spoolListEmitRec(s, r);
}

static int spoolListFinish(LsSpoolmanListStream* s, const char** data, size_t* len) {
  s->phase = 3;
  *data = "]";
  *len = 1;
  return 0;
}

static int streamStepDesc(LsSpoolmanListStream* s, const char** data, size_t* len) {
  if (s->limit > 0 && s->emitted >= s->limit) return spoolListFinish(s, data, len);
  bool found = false;
  uint32_t bestId = 0;
  int bestActive = -1, bestArch = -1;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec sp;
    if (lsStoreGetSpool(s->ctx->store, (int)i, sp) != LS_OK) continue;
    if (!s->arch && sp.archived) continue;
    if (sp.id >= s->lastId || (found && sp.id <= bestId)) continue;
    if (!streamPathMatch(s, sp.ss_key, nullptr, sp.id)) continue;
    found = true; bestId = sp.id; bestActive = (int)i; bestArch = -1;
  }
  const uint32_t archN = (s->arch && s->ctx->archive && s->ctx->archive_read) ? s->ctx->archive->count : 0;
  for (uint32_t i = 0; i < archN; i++) {
    char k[LS_KEY_CHARS + 1u];
    lsArchiveIndexEntryKey(&s->ctx->archive->entries[i], k);
    const uint32_t id = s->ctx->archive->entries[i].spool_id;
    if (id >= s->lastId || (found && id <= bestId)) continue;
    if (!streamPathMatch(s, k, nullptr, id)) continue;
    found = true; bestId = id; bestActive = -1; bestArch = (int)i;
  }
  if (!found) return spoolListFinish(s, data, len);
  bool ok = false;
  if (bestActive >= 0) {
    LsSpoolRec sp;
    if (lsStoreGetSpool(s->ctx->store, bestActive, sp) == LS_OK) {
      lsSpoolColdLoad(*s->ctx, s->ctx->store, bestActive, sp);
      ok = spoolListEmitActive(s, (uint32_t)bestActive, sp);
    }
  } else {
    ok = spoolListEmitArchive(s, (uint32_t)bestArch);
  }
  s->lastId = bestId;
  s->emitted++;
  if (!ok) { s->phase = 3; return 2; }
  *data = s->buf; *len = s->out_len;
  return 0;
}

int lsSpoolmanListStep(LsSpoolmanListStream* s, const char** data, size_t* len) {
  if (!s) return 1;
  if (s->phase == 0) { s->phase = 1; *data = "["; *len = 1; return 0; }
  if (s->phase == 1) {
    if (s->desc) return streamStepDesc(s, data, len);
    if (s->limit > 0 && s->emitted >= s->limit) return spoolListFinish(s, data, len);
    for (; s->slot < LS_MAX_ACTIVE_SPOOLS; s->slot++) {
      LsSpoolRec sp;
      if (lsStoreGetSpool(s->ctx->store, (int)s->slot, sp) != LS_OK) continue;
      if (!s->arch && sp.archived) continue;
      if (!streamPathMatch(s, sp.ss_key, nullptr, sp.id)) continue;
      const uint32_t slot = s->slot++;
      lsSpoolColdLoad(*s->ctx, s->ctx->store, (int)slot, sp);
      s->emitted++;
      if (!spoolListEmitActive(s, slot, sp)) { s->phase = 3; return 2; }
      *data = s->buf; *len = s->out_len;
      return 0;
    }
    if (s->arch && s->ctx->archive && s->ctx->archive_read && s->ctx->archive->count > 0) {
      s->phase = 2;
      s->arch_slot = 0;
      return lsSpoolmanListStep(s, data, len);
    }
    return spoolListFinish(s, data, len);
  }
  if (s->phase == 2) {
    while (s->arch_slot < s->ctx->archive->count) {
      if (s->limit > 0 && s->emitted >= s->limit) return spoolListFinish(s, data, len);
      const uint32_t slot = s->arch_slot++;
      char k[LS_KEY_CHARS + 1u];
      lsArchiveIndexEntryKey(&s->ctx->archive->entries[slot], k);
      if (!streamPathMatch(s, k, nullptr, s->ctx->archive->entries[slot].spool_id)) continue;
      s->emitted++;
      if (!spoolListEmitArchive(s, slot)) { s->phase = 3; return 2; }
      *data = s->buf; *len = s->out_len;
      return 0;
    }
    return spoolListFinish(s, data, len);
  }
  return 1;
}

void lsSpoolmanListEnd(LsSpoolmanListStream* s) { free(s); }
