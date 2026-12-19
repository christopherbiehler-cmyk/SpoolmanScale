"""Host test: the card cold files (long fields, extras, comments) and the
archive record round trip through export and both import paths (in-memory and
streamed), and the hot PSRAM budget stays under 350 KB with 400 active and
2000 archived spools."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "local_store_ram.h"
#include "services/local_export.h"
#include "services/local_import.h"
#include "services/local_storage.h"
#include "services/local_store_internal.h"
#include "services/local_archive.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

static SimCard g_sim;
static LsIo g_io;
static LsStore g_st;
static LsArchiveIndex g_arch;
static LsStorage g_dev;

static void pumpDev(LsStorage* dev, LsStore* st);

static void fresh(SimCard* sim, LsIo* io, LsStore* st, LsArchiveIndex* arch, LsStorage* dev) {
  memset(sim, 0, sizeof(*sim));
  sim->card_present = 1;
  simArmCut(sim, -1, false);
  simBind(io, sim);
  assert(lsStorageSetup(io, st, arch, 0x123456789AULL, dev) == LS_OK);
  pumpDev(dev, st);
}
static const char* expComment(void* ctx, uint8_t type, int slot) {
  static char bufs[3][LS_MAX_COMMENT_BYTES];
  if (slot < 0) return "";
  const int idx = type == LS_TYPE_SPOOL ? 0 : type == LS_TYPE_FILAMENT ? 1 : 2;
  bufs[idx][0] = '\0';
  if (lsStorageCommentReadFor((LsStorage*)ctx, type, (uint32_t)slot, bufs[idx], LS_MAX_COMMENT_BYTES) != LS_OK)
    bufs[idx][0] = '\0';
  return bufs[idx];
}
static bool expColdLoad(void* ctx, uint8_t type, int slot, void* rec) {
  return slot >= 0 && lsStorageColdRead((LsStorage*)ctx, type, (uint32_t)slot, rec) == LS_OK;
}
struct Sink { std::string s; };
static bool sinkFn(void* ctx, const char* data, size_t len) {
  ((Sink*)ctx)->s.append(data, len);
  return true;
}

static const char* ARCHIVE_SEED_UID = "04AA000000000001";
static const char* ACTIVE_UID = "04BB000000000002";

static void pumpDev(LsStorage* dev, LsStore* st) {
  for (int i = 0; i < 8000; i++) {
    const bool dirty = st->seq > dev->last_stand_seq;
    const bool busy = dev->loading || dev->wr_phase != LS_WR_IDLE || dev->force_write || dirty;
    if (!busy) break;
    lsStorageStep(dev, true, (uint32_t)(1000 + i * 5));
  }
}

static const char* buildExport() {
  fresh(&g_sim, &g_io, &g_st, &g_arch, &g_dev);
  LsVendorRec v = {};
  v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  v.valid = LS_VENV_EMPTY_SPOOL_WEIGHT; v.empty_spool_weight = 196.0f;
  strcpy(v.external_id, "vendor-ext"); lsExtraSet(&v.extra, "maker_note", "vx");
  assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  assert(lsStorageColdWrite(&g_dev, LS_TYPE_VENDOR, 0, &v) == LS_OK);
  assert(lsStorageCommentWriteFor(&g_dev, LS_TYPE_VENDOR, 0, "Vendor comment") == LS_OK);

  LsFilamentRec f = {};
  f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.material, "PLA"); strcpy(f.name, "Matte Black");
  f.density = 1.24f; f.diameter = 1.75f; f.valid = LS_FILV_WEIGHT | LS_FILV_PRICE;
  f.weight = 1000.0f; f.price = 19.9f;
  strcpy(f.article_number, "A-123"); strcpy(f.external_id, "ext-42");
  strcpy(f.multi_color_hexes, "112233,445566"); lsExtraSet(&f.extra, "drying", "\"55 C\"");
  assert(lsStoreAddFilament(&g_st, f) == LS_OK);
  assert(lsStorageColdWrite(&g_dev, LS_TYPE_FILAMENT, 0, &f) == LS_OK);
  assert(lsStorageCommentWriteFor(&g_dev, LS_TYPE_FILAMENT, 0, "Filament comment") == LS_OK);

  LsSpoolRec s = {};
  s.id = 12; strcpy(s.ss_key, "KEY00012"); s.filament_id = 3;
  s.valid = LS_SPV_FILAMENT | LS_SPV_INITIAL | LS_SPV_USED | LS_SPV_PRICE | LS_SPV_REGISTERED;
  s.initial_weight = 1000.0f; s.used_weight = 250.0f; s.price = 24.5f;
  s.registered = 1733900000u; strcpy(s.location, "Shelf A"); strcpy(s.lot_nr, "LOT-9");
  lsExtraSet(&s.extra, "app_id", "\"app-7\"");
  s.tag_count = 1; strcpy(s.tags[0].uid, ACTIVE_UID); s.tags[0].format = LS_TAGFMT_NTAG;
  assert(lsStoreAddSpool(&g_st, s) == LS_OK);
  assert(lsStorageColdWrite(&g_dev, LS_TYPE_SPOOL, 0, &s) == LS_OK);
  assert(lsStorageCommentWriteFor(&g_dev, LS_TYPE_SPOOL, 0, "Spool comment") == LS_OK);

  // One archived spool with cold fields, comments and its own tag.
  LsSpoolRec a = s;
  a.id = 100; strcpy(a.ss_key, "KEY00100"); a.rev_seq = 20; a.archived = 1;
  lsExtraSet(&a.extra, "app_id", "\"app-old\"");
  a.tag_count = 0;
  LsFilamentRec af = f; LsVendorRec av = v;
  const char* comments[3] = { "Old spool comment", "Old filament comment", "Old vendor comment" };
  assert(lsStorageArchiveAddEx(&g_dev, a, af, av, comments) == LS_OK);
  assert(lsStoreTagAdd(&g_st, ARCHIVE_SEED_UID, LS_TYPE_SPOOL, 100, "bambu", 1700000000u) == LS_OK);
  g_st.seq = 25;
  pumpDev(&g_dev, &g_st);

  Sink sink;
  char buf[4096];
  LsExportOut eo = { 1734000000u, buf, sizeof(buf), sinkFn, &sink,
                     nullptr, nullptr, lsArchiveExportJson, &g_dev,
                     &g_dev, expColdLoad, expComment };
  assert(lsExportWrite(&g_st, eo));
  static std::string json;
  json = sink.s;
  return json.c_str();
}

static void verifyCard(LsStorage* dev) {
  // Active cold fields and comments came back from the card files.
  LsVendorRec v = {}; LsFilamentRec f = {}; LsSpoolRec s = {};
  assert(lsStorageColdRead(dev, LS_TYPE_VENDOR, 0, &v) == LS_OK);
  char val[64];
  assert(strcmp(v.external_id, "vendor-ext") == 0);
  assert(lsExtraGet(&v.extra, "maker_note", val, sizeof(val)) && strcmp(val, "vx") == 0);
  char c[128];
  assert(lsStorageCommentReadFor(dev, LS_TYPE_VENDOR, 0, c, sizeof(c)) == LS_OK && strcmp(c, "Vendor comment") == 0);
  assert(lsStorageColdRead(dev, LS_TYPE_FILAMENT, 0, &f) == LS_OK);
  assert(strcmp(f.article_number, "A-123") == 0 && strcmp(f.external_id, "ext-42") == 0);
  assert(strcmp(f.multi_color_hexes, "112233,445566") == 0 && f.price == 19.9f);
  assert(lsExtraGet(&f.extra, "drying", val, sizeof(val)) && strcmp(val, "\"55 C\"") == 0);
  assert(lsStorageCommentReadFor(dev, LS_TYPE_FILAMENT, 0, c, sizeof(c)) == LS_OK && strcmp(c, "Filament comment") == 0);
  assert(lsStorageColdRead(dev, LS_TYPE_SPOOL, 0, &s) == LS_OK);
  assert(strcmp(s.lot_nr, "LOT-9") == 0 && s.price == 24.5f);
  assert(lsStorageCommentReadFor(dev, LS_TYPE_SPOOL, 0, c, sizeof(c)) == LS_OK && strcmp(c, "Spool comment") == 0);
  assert(dev->archive->count == 1);
  LsSpoolRec a = {}; LsFilamentRec af = {}; LsVendorRec av = {};
  assert(lsStorageArchiveRead(dev, 0, a, af, av) == LS_OK);
  assert(a.id == 100 && strcmp(a.lot_nr, "LOT-9") == 0 && af.price == 19.9f);
  assert(lsStorageArchiveCommentRead(dev, 0, 0, c, sizeof(c)) == LS_OK && strcmp(c, "Old spool comment") == 0);
  assert(lsStorageArchiveCommentRead(dev, 0, 1, c, sizeof(c)) == LS_OK && strcmp(c, "Old filament comment") == 0);
  assert(lsStorageArchiveCommentRead(dev, 0, 2, c, sizeof(c)) == LS_OK && strcmp(c, "Old vendor comment") == 0);
}

int main() {
  assert(sizeof(LsStore) + sizeof(LsArchiveIndex) < 350000u);
  const char* json = buildExport();
  assert(strstr(json, "\"format_version\":2") != nullptr);
  assert(strstr(json, "\"vendor-ext\"") != nullptr && strstr(json, "\"A-123\"") != nullptr);
  assert(strstr(json, "\"Spool comment\"") != nullptr && strstr(json, "\"Old vendor comment\"") != nullptr);
  assert(strstr(json, ACTIVE_UID) != nullptr && strstr(json, ARCHIVE_SEED_UID) != nullptr);
  assert(strstr(json, "\"app_id\":\"\\\"app-old\\\"\"") != nullptr);
  assert(strstr(json, "\"price\":24.5") != nullptr);

  // DOM import into a fresh card.
  static SimCard sim2; static LsIo io2; static LsStore st2; static LsArchiveIndex arch2; static LsStorage dev2;
  fresh(&sim2, &io2, &st2, &arch2, &dev2);
  char err[128];
  LsImportIn in = { json, strlen(json), &dev2, err, sizeof(err) };
  LsStore* ns = nullptr;
  assert(localImportFromJson(in, &ns) == LS_OK);
  assert(ns != nullptr);
  assert(lsStoreTagCountForOwner(ns, LS_TYPE_SPOOL, 12) == 1);
  assert(lsStoreTagCountForOwner(ns, LS_TYPE_SPOOL, 100) == 1);
  assert(lsStoreTagOwner(ns, ARCHIVE_SEED_UID, nullptr, nullptr));
  // Imports stage the active cold/comment files and swap them in when the
  // new stand is verified; finish that step before inspecting the card.
  assert(lsStorageImportBegin(&dev2, ns));
  pumpDev(&dev2, &st2);
  assert(dev2.store == ns);
  verifyCard(&dev2);

  // Stream import into another fresh card.
  static SimCard sim3; static LsIo io3; static LsStore st3; static LsArchiveIndex arch3; static LsStorage dev3;
  fresh(&sim3, &io3, &st3, &arch3, &dev3);
  static const char* jp = json; static size_t jp_pos = 0; static size_t jp_len = 0;
  jp = json; jp_pos = 0; jp_len = strlen(json);
  auto readFn = [](void* ctx, char* buf, size_t cap) -> size_t {
    (void)ctx;
    size_t left = jp_len - jp_pos;
    if (left > cap) left = cap;
    memcpy(buf, jp + jp_pos, left);
    jp_pos += left;
    return left;
  };
  auto rewindFn = [](void* ctx) -> bool { (void)ctx; jp_pos = 0; return true; };
  LsImportStream stream = { nullptr, readFn, rewindFn };
  LsStore* ns3 = nullptr;
  assert(localImportFromStream(stream, &dev3, err, sizeof(err), &ns3) == LS_OK);
  assert(lsStorageImportBegin(&dev3, ns3));
  pumpDev(&dev3, &st3);
  assert(dev3.store == ns3);
  verifyCard(&dev3);

  // A failed import must not touch the active cold/comment files or lose the
  // in-memory archive index: cold/comment/archive writes are staged until the
  // new stand is verified.
  const char* bad_json = R"JSON({
    "format_version": 2, "inventory_id": "7K3M9QPX",
    "vendors": [{"id": 7, "name": "Bambu Lab", "empty_spool_weight": 196,
                 "external_id": "CORRUPT", "comment": "bad vendor comment",
                 "extra": {"ss_key": "KEYV0007"}}],
    "filaments": [], "spools": [{"remaining_weight": 1}],
    "archive": [{"id": 100, "remaining_weight": 1, "archived": true,
                 "filament": {"id": 3, "name": "Old PLA"}}]
  })JSON";
  LsImportIn badin = { bad_json, strlen(bad_json), &dev3, err, sizeof(err) };
  LsStore* badns = nullptr;
  assert(localImportFromJson(badin, &badns) != LS_OK && badns == nullptr);
  assert(dev3.import_archive == 0);
  dev3.store = ns3;
  verifyCard(&dev3);
  assert(!simFileExists(&sim3, LS_PATH_VENDOR_COLD_NEW));
  assert(!simFileExists(&sim3, LS_PATH_COMMENTS_NEW));
  assert(!simFileExists(&sim3, LS_PATH_ARCHIVE_NEW));
  assert(!simFileExists(&sim3, LS_PATH_ARCHIVE_INDEX_NEW));

  // Duplicate archive ids fail after the temporary archive already received
  // the first entry; abort must restore the active archive index.
  const char* bad_arch = R"JSON({
    "format_version": 2, "inventory_id": "7K3M9QPX",
    "vendors": [], "filaments": [], "spools": [],
    "archive": [
      {"id": 200, "remaining_weight": 1, "archived": true,
       "filament": {"id": 3, "name": "X"}},
      {"id": 200, "remaining_weight": 1, "archived": true,
       "filament": {"id": 3, "name": "X"}}
    ]
  })JSON";
  badin.json = bad_arch;
  badin.len = strlen(bad_arch);
  badns = nullptr;
  assert(localImportFromJson(badin, &badns) != LS_OK && badns == nullptr);
  assert(dev3.import_archive == 0);
  assert(dev3.archive->count == 1 && lsArchiveFindByNumber(dev3.archive, 100) == 0);
  LsSpoolRec ar = {}; LsFilamentRec arf = {}; LsVendorRec arv = {};
  assert(lsStorageArchiveRead(&dev3, 0, ar, arf, arv) == LS_OK && ar.id == 100);

  // A 4096-byte UTF-8 comment (1024 four-byte characters) round-trips fully.
  char* big = (char*)malloc(LS_MAX_COMMENT_BYTES + 1u);
  char* rd = (char*)malloc(LS_COMMENT_BUF_BYTES);
  assert(big && rd);
  for (int i = 0; i < 1024; i++) {
    big[i * 4] = (char)0xF0; big[i * 4 + 1] = (char)0x9F;
    big[i * 4 + 2] = (char)0x98; big[i * 4 + 3] = (char)0x80;
  }
  big[LS_MAX_COMMENT_BYTES] = '\0';
  assert(lsCommentValid(big));
  assert(lsStorageCommentWriteFor(&dev3, LS_TYPE_VENDOR, 0, big) == LS_OK);
  assert(lsStorageCommentReadFor(&dev3, LS_TYPE_VENDOR, 0, rd, LS_COMMENT_BUF_BYTES) == LS_OK);
  assert(strlen(rd) == LS_MAX_COMMENT_BYTES && memcmp(rd, big, LS_MAX_COMMENT_BYTES) == 0);
  free(big);
  free(rd);
  return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    t = Path(tmp)
    stub = t / "stub"
    stub.mkdir()
    (stub / "esp_heap_caps.h").write_text(
        "#pragma once\n#include <stdlib.h>\n#include <stdint.h>\n"
        "#define MALLOC_CAP_SPIRAM 0\n"
        "static inline void* heap_caps_malloc(size_t n, uint32_t) { return malloc(n); }\n"
        "static inline void* heap_caps_realloc(void* p, size_t n, uint32_t) { return realloc(p, n); }\n"
        "static inline void heap_caps_free(void* p) { free(p); }\n")
    cpp = t / "t.cpp"
    binary = t / "t"
    cpp.write_text(source)
    arj = root / ".pio/libdeps/wt32-sc01-plus-test/ArduinoJson/src"
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "src"), "-I", str(root / "test"),
                    "-I", str(stub), "-I", str(arj),
                    str(cpp),
                    str(root / "src/services/local_import.cpp"),
                    str(root / "src/services/local_import_stream.cpp"),
                    str(root / "src/services/local_storage.cpp"),
                    str(root / "src/services/local_storage_archive.cpp"),
                    str(root / "src/services/local_storage_probe.cpp"),
                    str(root / "src/services/local_archive.cpp"),
                    str(root / "src/services/local_changes.cpp"),
                    str(root / "src/services/local_export.cpp"),
                    str(root / "src/services/local_spoolman_json.cpp"),
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/local_store_entries.cpp"),
                    str(root / "src/services/local_store.cpp"),
                    str(root / "src/services/local_store_state.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local cold roundtrip: ok")
