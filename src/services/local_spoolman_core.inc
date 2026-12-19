// Shared helpers of the local Spoolman emulator (included by local_spoolman.cpp).

#include <time.h>

static uint32_t nowEpoch() {
  const time_t t = time(nullptr);
  return t > 1000000000 ? (uint32_t)t : 0;
}

static uint32_t nextStamp(uint32_t prev) {
  uint32_t n = nowEpoch();
  if (n <= prev) n = prev + 1u;
  if (n == 0) n = 1;
  return n;
}

static int err(Jw* w, int status, const char* code, const char* msg) {
  setErr(code);
  jwRaw(w, "{\"message\":");
  jwStr(w, msg ? msg : "");
  jwRaw(w, ",\"code\":");
  jwStr(w, code ? code : "");
  jwRaw(w, "}");
  return status;
}

struct LsCommit {
  uint8_t type;
  uint32_t seq;
  const uint8_t* pay;
  uint16_t plen;
  bool required;
};

static int commitEntry(const LsSpoolmanCtx& ctx, Jw& w, const LsCommit& c) {
  LsEntryView ev = {};
  ev.type = c.type;
  ev.seq = c.seq;
  snprintf(ev.inventory_id, sizeof(ev.inventory_id), "%s", ctx.store->inventory_id);
  ev.payload = c.pay;
  ev.payload_len = c.plen;
  uint8_t ent[LS_ENTRY_OVERHEAD + 640];
  if (c.plen > 640) return err(&w, 500, "LS-14", "entry too large");
  const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
  if (!elen) return err(&w, 500, "LS-14", "encode");
  if (!ctx.commit) return c.required ? err(&w, 501, "", "read only") : 0;
  const int st = ctx.commit(ctx.commit_ctx, ent, elen);
  if (st == LS_OK) return 0;
  if (st == LS_ERR_FULL) return err(&w, 503, "LS-05", "buffer full");
  if (st == LS_ERR_LIMIT) return err(&w, 422, "LS-09", "limit reached");
  if (st == LS_ERR_DUPLICATE) return err(&w, 409, "", "duplicate");
  return err(&w, 500, "LS-14", "commit failed");
}


static int deleteTarget(const LsSpoolmanCtx& ctx, uint8_t target, uint32_t id, Jw& w) {
  int exists = -1;
  if (target == LS_TYPE_SPOOL) exists = lsStoreFindSpoolById(ctx.store, id);
  else if (target == LS_TYPE_FILAMENT) exists = lsStoreFindFilamentById(ctx.store, id);
  else if (target == LS_TYPE_VENDOR) exists = lsStoreFindVendorById(ctx.store, id);
  else exists = lsStoreFindFieldDefById(ctx.store, id);
  if (exists < 0) return err(&w, 404, "", "not found");
  uint8_t pay[5];
  lsPayloadDelete(target, id, pay);
  const uint32_t seq = lsStoreNextSeq(ctx.store);
  LsCommit c = { LS_ENTRY_DELETE, seq, pay, 5, true };
  const int cc = commitEntry(ctx, w, c);
  if (cc) return cc;
  jwRaw(&w, "{}");
  return 200;
}

// Fallback in-memory cold data only used when no card port is attached (host
// emulator tests without storage). On the device the card port is always set.
struct ColdNode {
  uint8_t type;
  uint16_t pad;
  uint32_t slot;
  void* rec;
  ColdNode* next;
};
static ColdNode* s_cold_nodes = nullptr;

static ColdNode* coldNode(uint8_t type, uint32_t slot) {
  for (ColdNode* n = s_cold_nodes; n; n = n->next) {
    if (n->type == type && n->slot == slot) return n;
  }
  return nullptr;
}

static void coldMerge(uint8_t type, void* dst, const void* src) {
  if (type == LS_TYPE_VENDOR) {
    LsVendorRec* d = (LsVendorRec*)dst; const LsVendorRec* s = (const LsVendorRec*)src;
    memcpy(d->external_id, s->external_id, sizeof(d->external_id));
    d->extra = s->extra;
  } else if (type == LS_TYPE_FILAMENT) {
    LsFilamentRec* d = (LsFilamentRec*)dst; const LsFilamentRec* s = (const LsFilamentRec*)src;
    memcpy(d->article_number, s->article_number, sizeof(d->article_number));
    memcpy(d->external_id, s->external_id, sizeof(d->external_id));
    memcpy(d->multi_color_hexes, s->multi_color_hexes, sizeof(d->multi_color_hexes));
    d->price = s->price; d->extra = s->extra;
  } else if (type == LS_TYPE_SPOOL) {
    LsSpoolRec* d = (LsSpoolRec*)dst; const LsSpoolRec* s = (const LsSpoolRec*)src;
    memcpy(d->lot_nr, s->lot_nr, sizeof(d->lot_nr));
    d->price = s->price; d->old_id_count = s->old_id_count;
    memcpy(d->old_ids, s->old_ids, sizeof(d->old_ids));
    d->extra = s->extra;
  }
}

static size_t recSizeOf(uint8_t type) {
  return type == LS_TYPE_VENDOR ? sizeof(LsVendorRec)
       : type == LS_TYPE_FILAMENT ? sizeof(LsFilamentRec) : sizeof(LsSpoolRec);
}

void lsColdLoadRec(const LsSpoolmanCtx& ctx, uint8_t type, int slot, void* rec) {
  if (!rec || slot < 0) return;
  if (ctx.cold_load) { (void)ctx.cold_load(ctx.cold_ctx, type, slot, rec); return; }
  ColdNode* n = coldNode(type, (uint32_t)slot);
  if (n) coldMerge(type, rec, n->rec);
}

bool lsColdSaveRec(const LsSpoolmanCtx& ctx, uint8_t type, int slot, const void* rec) {
  if (!rec || slot < 0) return false;
  if (ctx.cold_save) return ctx.cold_save(ctx.cold_ctx, type, slot, rec);
  ColdNode* n = coldNode(type, (uint32_t)slot);
  if (!n) {
    n = (ColdNode*)calloc(1, sizeof(ColdNode));
    if (!n) return false;
    n->type = type;
    n->slot = (uint32_t)slot;
    n->rec = calloc(1, recSizeOf(type));
    if (!n->rec) { free(n); return false; }
    n->next = s_cold_nodes;
    s_cold_nodes = n;
  }
  memcpy(n->rec, rec, recSizeOf(type));
  return true;
}

struct CommentNode {
  uint8_t type;
  uint32_t slot;
  char* text;
  CommentNode* next;
};
static CommentNode* s_comment_nodes = nullptr;

static CommentNode* commentNode(uint8_t type, int slot, bool create) {
  for (CommentNode* n = s_comment_nodes; n; n = n->next) {
    if (n->type == type && n->slot == (uint32_t)slot) return n;
  }
  if (!create) return nullptr;
  CommentNode* n = (CommentNode*)calloc(1, sizeof(CommentNode));
  if (!n) return nullptr;
  n->type = type;
  n->slot = (uint32_t)slot;
  n->next = s_comment_nodes;
  s_comment_nodes = n;
  return n;
}

const char* lsCommentGet(const LsSpoolmanCtx& ctx, uint8_t type, int slot) {
  if (ctx.comment_get) return ctx.comment_get(ctx.cold_ctx, type, slot);
  CommentNode* n = commentNode(type, slot, false);
  return n && n->text ? n->text : "";
}

bool lsCommentSet(const LsSpoolmanCtx& ctx, uint8_t type, int slot, const char* text) {
  if (ctx.comment_set) return ctx.comment_set(ctx.cold_ctx, type, slot, text ? text : "");
  CommentNode* n = commentNode(type, slot, true);
  if (!n) return false;
  free(n->text);
  n->text = (char*)malloc(strlen(text ? text : "") + 1u);
  if (!n->text) return false;
  strcpy(n->text, text ? text : "");
  return true;
}

const char* lsArchiveComment(const LsSpoolmanCtx& ctx, uint32_t slot, uint8_t which) {
  if (ctx.archive_comment_get) return ctx.archive_comment_get(ctx.cold_ctx, slot, which);
  (void)slot; (void)which;
  return "";
}

void lsSpoolColdLoad(const LsSpoolmanCtx& ctx, const LsStore* store, int slot, LsSpoolRec& s) {
  (void)store;
  lsColdLoadRec(ctx, LS_TYPE_SPOOL, slot, &s);
}

void lsFilamentColdLoad(const LsSpoolmanCtx& ctx, const LsStore* store, int slot, LsFilamentRec& f) {
  (void)store;
  lsColdLoadRec(ctx, LS_TYPE_FILAMENT, slot, &f);
}

void lsVendorColdLoad(const LsSpoolmanCtx& ctx, const LsStore* store, int slot, LsVendorRec& v) {
  (void)store;
  lsColdLoadRec(ctx, LS_TYPE_VENDOR, slot, &v);
}

void lsLookupFilamentVendor(const LsStore* s, uint32_t filament_id, LsFilamentRec* f, LsVendorRec* v) {
  memset(f, 0, sizeof(*f));
  memset(v, 0, sizeof(*v));
  const int fs = lsStoreFindFilamentById(s, filament_id);
  if (fs < 0) return;
  (void)lsStoreGetFilament(s, fs, *f);
  const int vs = lsStoreFindVendorById(s, f->vendor_id);
  if (vs >= 0) (void)lsStoreGetVendor(s, vs, *v);
}

void lsLoadFilVendor(const LsSpoolmanCtx& ctx, const LsStore* store, uint32_t filament_id,
                     LsFilVendor& out) {
  memset(&out, 0, sizeof(out));
  out.fslot = lsStoreFindFilamentById(store, filament_id);
  if (out.fslot < 0) return;
  (void)lsStoreGetFilament(store, out.fslot, out.f);
  lsColdLoadRec(ctx, LS_TYPE_FILAMENT, out.fslot, &out.f);
  out.vslot = lsStoreFindVendorById(store, out.f.vendor_id);
  if (out.vslot >= 0) {
    (void)lsStoreGetVendor(store, out.vslot, out.v);
    lsColdLoadRec(ctx, LS_TYPE_VENDOR, out.vslot, &out.v);
  }
}

bool lsSpoolHasTag(const LsStore* store, const LsSpoolRec& s, const char* uid) {
  if (!store) return false;
  uint8_t type = 0; uint32_t id = 0;
  if (!lsStoreTagOwner(store, uid, &type, &id)) return false;
  return type == LS_TYPE_SPOOL && id == s.id;
}

void emitSpoolJson(const LsSpoolmanCtx& ctx, Jw& w, const LsSpoolRec& s,
                   const LsFilamentRec* f, const LsVendorRec* v, int fslot, int vslot,
                   uint32_t spoolSlot, uint32_t archSlot, bool archived) {
  const bool fromArchive = archived && spoolSlot == 0xFFFFFFFFu;
  const char* cs = fromArchive ? lsArchiveComment(ctx, archSlot, 0)
                               : lsCommentGet(ctx, LS_TYPE_SPOOL, (int)spoolSlot);
  const char* cf = fromArchive ? lsArchiveComment(ctx, archSlot, 1)
                  : (f && fslot >= 0 ? lsCommentGet(ctx, LS_TYPE_FILAMENT, fslot) : "");
  const char* cv = fromArchive ? lsArchiveComment(ctx, archSlot, 2)
                  : (v && vslot >= 0 ? lsCommentGet(ctx, LS_TYPE_VENDOR, vslot) : "");
  LsJsonCtx jc = { ctx.store, ctx.base_url, cs, cf, cv };
  jwSpool(&w, s, f && f->id ? f : nullptr, v && v->id ? v : nullptr, &jc);
}

void emitFilamentJson(const LsSpoolmanCtx& ctx, Jw& w, const LsFilamentRec& f,
                      const LsVendorRec* v, int fslot, int vslot) {
  LsJsonCtx jc = { ctx.store, ctx.base_url, nullptr,
                   fslot >= 0 ? lsCommentGet(ctx, LS_TYPE_FILAMENT, fslot) : "",
                   v && vslot >= 0 ? lsCommentGet(ctx, LS_TYPE_VENDOR, vslot) : "" };
  jwFilament(&w, f, v && v->id ? v : nullptr, &jc);
}

void emitVendorJson(const LsSpoolmanCtx& ctx, Jw& w, const LsVendorRec& v, int vslot) {
  LsJsonCtx jc = { ctx.store, ctx.base_url, nullptr, nullptr,
                   vslot >= 0 ? lsCommentGet(ctx, LS_TYPE_VENDOR, vslot) : "" };
  jwVendor(&w, v, &jc);
}

const char* lsCommentOf(const LsSpoolmanCtx& ctx, uint8_t type, int slot) {
  return lsCommentGet(ctx, type, slot);
}
