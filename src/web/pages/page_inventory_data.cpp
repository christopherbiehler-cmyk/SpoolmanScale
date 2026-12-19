#include "web/pages/page_inventory_data.h"

#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>

#include "hardware/local_storage_hw.h"
#include "services/local_archive.h"
#include "services/local_storage.h"

static char* invCommentBuf() {
  static char* buf = nullptr;
  if (!buf) buf = (char*)heap_caps_malloc(3u * LS_COMMENT_BUF_BYTES, MALLOC_CAP_SPIRAM);
  return buf;
}

static int invCommentIdx(uint8_t type) {
  return type == LS_TYPE_SPOOL ? 0 : type == LS_TYPE_FILAMENT ? 1 : 2;
}

static const char* invComment(LsStorage* dev, uint8_t type, int slot) {
  char* base = invCommentBuf();
  if (!base || slot < 0) return "";
  char* b = base + (size_t)invCommentIdx(type) * LS_COMMENT_BUF_BYTES;
  b[0] = '\0';
  if (!dev || lsStorageCommentReadFor(dev, type, (uint32_t)slot, b, LS_COMMENT_BUF_BYTES) != LS_OK)
    b[0] = '\0';
  return b;
}

static const char* invArchiveComment(LsStorage* dev, uint32_t slot, uint8_t which) {
  char* base = invCommentBuf();
  if (!base || !dev) return "";
  char* b = base + (size_t)which * LS_COMMENT_BUF_BYTES;
  b[0] = '\0';
  if (lsStorageArchiveCommentRead(dev, slot, which, b, LS_COMMENT_BUF_BYTES) != LS_OK) b[0] = '\0';
  return b;
}

struct InvScratch {
  LsSpoolRec s;
  LsFilamentRec f;
  LsVendorRec v;
  int fslot;
  int vslot;
};

static InvScratch* invScratch() {
  static InvScratch* p = nullptr;
  if (!p) p = (InvScratch*)heap_caps_malloc(sizeof(InvScratch), MALLOC_CAP_SPIRAM);
  return p;
}

static bool invLoadEntities(const LsStore* st, const LsSpoolRec& s, LsStorage* dev,
                            InvScratch* e) {
  memset(&e->f, 0, sizeof(e->f));
  memset(&e->v, 0, sizeof(e->v));
  e->fslot = lsStoreFindFilamentById(st, s.filament_id);
  e->vslot = -1;
  if (e->fslot < 0) return false;
  if (lsStoreGetFilament(st, e->fslot, e->f) != LS_OK) return false;
  if (dev) (void)lsStorageColdRead(dev, LS_TYPE_FILAMENT, (uint32_t)e->fslot, &e->f);
  if (!e->f.vendor_id) return true;
  e->vslot = lsStoreFindVendorById(st, e->f.vendor_id);
  if (e->vslot >= 0) {
    if (lsStoreGetVendor(st, e->vslot, e->v) == LS_OK && dev)
      (void)lsStorageColdRead(dev, LS_TYPE_VENDOR, (uint32_t)e->vslot, &e->v);
  }
  return true;
}

void invSendSpoolObj(WebServer& srv, const LsStore* st, const LsSpoolRec& s, bool* first) {
  char* buf = (char*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
  InvScratch* sc = invScratch();
  if (!buf || !sc) { free(buf); return; }
  LsStorage* dev = localInventoryDev();
  sc->s = s;
  const int sslot = lsStoreFindSpoolById(st, s.id);
  if (dev && sslot >= 0) (void)lsStorageColdRead(dev, LS_TYPE_SPOOL, (uint32_t)sslot, &sc->s);
  invLoadEntities(st, sc->s, dev, sc);
  LsSpoolRec& s2 = sc->s;
  Jw w;
  jwInit(&w, buf, 4096);
  LsJsonCtx jc = { st, nullptr,
                   dev && sslot >= 0 ? invComment(dev, LS_TYPE_SPOOL, sslot) : "",
                   dev && sc->fslot >= 0 ? invComment(dev, LS_TYPE_FILAMENT, sc->fslot) : "",
                   dev && sc->vslot >= 0 ? invComment(dev, LS_TYPE_VENDOR, sc->vslot) : "" };
  jwSpool(&w, s2, sc->f.id ? &sc->f : nullptr, sc->v.id ? &sc->v : nullptr, &jc);
  if (w.ok) {
    if (!*first) srv.sendContent(",");
    *first = false;
    srv.sendContent(buf, w.pos);
  }
  free(buf);
}

void invStreamSpools(WebServer& srv, const LsStore* st, bool with_archive) {
  char head[160];
  snprintf(head, sizeof(head),
           "{\"format_version\":%u,\"inventory_id\":\"%s\",\"seq\":%u,\"spools\":[",
           (unsigned)LS_FORMAT_VERSION, st->inventory_id, (unsigned)st->seq);
  srv.sendContent(head);
  bool first = true;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(st, (int)i, s) != LS_OK) continue;
    invSendSpoolObj(srv, st, s, &first);
  }
  const LsArchiveIndex* arch = localInventoryArchive();
  LsStorage* dev = localInventoryDev();
  if (with_archive && arch && dev) {
    char* buf = (char*)heap_caps_malloc(4096, MALLOC_CAP_SPIRAM);
    InvScratch* sc = invScratch();
    for (uint32_t i = 0; buf && sc && i < arch->count; i++) {
      LsSpoolRec& sp = sc->s; LsFilamentRec& fil = sc->f; LsVendorRec& ven = sc->v;
      memset(&sp, 0, sizeof(sp)); memset(&fil, 0, sizeof(fil)); memset(&ven, 0, sizeof(ven));
      if (lsStorageArchiveRead(dev, i, sp, fil, ven) != LS_OK) continue;
      Jw w;
      jwInit(&w, buf, 4096);
      sp.archived = 1;
      LsJsonCtx jc = { st, nullptr, invArchiveComment(dev, i, 0), invArchiveComment(dev, i, 1),
                       invArchiveComment(dev, i, 2) };
      jwSpool(&w, sp, fil.id ? &fil : nullptr, ven.id ? &ven : nullptr, &jc);
      if (!w.ok) continue;
      if (!first) srv.sendContent(",");
      first = false;
      srv.sendContent(buf, w.pos);
    }
    free(buf);
  }
  srv.sendContent("]}");
  srv.sendContent("");
}

bool invEmitArchivedSpool(Jw* w, uint32_t id) {
  const LsArchiveIndex* arch = localInventoryArchive();
  LsStorage* dev = localInventoryDev();
  if (!arch || !dev) return false;
  const int ai = lsArchiveFindByNumber(arch, id);
  if (ai < 0) return false;
  InvScratch* sc = invScratch();
  if (!sc) return false;
  LsSpoolRec& s = sc->s; LsFilamentRec& f = sc->f; LsVendorRec& v = sc->v;
  memset(&s, 0, sizeof(s)); memset(&f, 0, sizeof(f)); memset(&v, 0, sizeof(v));
  if (lsStorageArchiveRead(dev, (uint32_t)ai, s, f, v) != LS_OK) return false;
  s.archived = 1;
  LsJsonCtx jc = { localInventoryStore(), nullptr,
                   invArchiveComment(dev, (uint32_t)ai, 0),
                   invArchiveComment(dev, (uint32_t)ai, 1),
                   invArchiveComment(dev, (uint32_t)ai, 2) };
  jwSpool(w, s, f.id ? &f : nullptr, v.id ? &v : nullptr, &jc);
  return true;
}

void invEmitChangeData(Jw* w, const LsStore* st, const LsChange& c) {
  if (c.del) { jwRaw(w, "null"); return; }
  LsStorage* dev = localInventoryDev();
  if (c.type == LS_TYPE_SPOOL) {
    if (c.archived) {
      if (!invEmitArchivedSpool(w, c.id)) jwRaw(w, "null");
      return;
    }
    InvScratch* sc = invScratch();
    if (!sc) { jwRaw(w, "null"); return; }
    LsSpoolRec& s = sc->s;
    memset(&s, 0, sizeof(s));
    const int sl = lsStoreFindSpoolById(st, c.id);
    if (sl < 0 || lsStoreGetSpool(st, sl, s) != LS_OK) { jwRaw(w, "null"); return; }
    if (dev) (void)lsStorageColdRead(dev, LS_TYPE_SPOOL, (uint32_t)sl, &s);
    invLoadEntities(st, s, dev, sc);
    LsJsonCtx jc = { st, nullptr,
                     dev ? invComment(dev, LS_TYPE_SPOOL, sl) : "",
                     dev && sc->fslot >= 0 ? invComment(dev, LS_TYPE_FILAMENT, sc->fslot) : "",
                     dev && sc->vslot >= 0 ? invComment(dev, LS_TYPE_VENDOR, sc->vslot) : "" };
    jwSpool(w, s, sc->f.id ? &sc->f : nullptr, sc->v.id ? &sc->v : nullptr, &jc);
  } else if (c.type == LS_TYPE_FILAMENT) {
    InvScratch* sc = invScratch();
    if (!sc) { jwRaw(w, "null"); return; }
    LsFilamentRec& f = sc->f; LsVendorRec& v = sc->v;
    memset(&f, 0, sizeof(f)); memset(&v, 0, sizeof(v));
    const int sl = lsStoreFindFilamentById(st, c.id);
    int vslot = -1;
    if (sl >= 0) {
      (void)lsStoreGetFilament(st, sl, f);
      if (dev) (void)lsStorageColdRead(dev, LS_TYPE_FILAMENT, (uint32_t)sl, &f);
      if (f.vendor_id) {
        vslot = lsStoreFindVendorById(st, f.vendor_id);
        if (vslot >= 0) {
          (void)lsStoreGetVendor(st, vslot, v);
          if (dev) (void)lsStorageColdRead(dev, LS_TYPE_VENDOR, (uint32_t)vslot, &v);
        }
      }
    }
    LsJsonCtx jc = { st, nullptr, nullptr,
                     dev && sl >= 0 ? invComment(dev, LS_TYPE_FILAMENT, sl) : "",
                     dev && vslot >= 0 ? invComment(dev, LS_TYPE_VENDOR, vslot) : "" };
    jwFilament(w, f, v.id ? &v : nullptr, &jc);
  } else if (c.type == LS_TYPE_VENDOR) {
    InvScratch* sc = invScratch();
    if (!sc) { jwRaw(w, "null"); return; }
    LsVendorRec& v = sc->v;
    memset(&v, 0, sizeof(v));
    const int sl = lsStoreFindVendorById(st, c.id);
    if (sl >= 0) {
      (void)lsStoreGetVendor(st, sl, v);
      if (dev) (void)lsStorageColdRead(dev, LS_TYPE_VENDOR, (uint32_t)sl, &v);
    }
    LsJsonCtx jc = { st, nullptr, nullptr, nullptr,
                     dev && sl >= 0 ? invComment(dev, LS_TYPE_VENDOR, sl) : "" };
    jwVendor(w, v, &jc);
  } else {
    jwRaw(w, "null");
  }
}
