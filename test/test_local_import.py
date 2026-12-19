"""Host test: import an export JSON (local_import.cpp + local_storage) on a
RAM card: active vendors/filaments/spools and the archive array are validated
and written, the import becomes a new stand, and invalid files answer LS-13
with the field and entry."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
arj = root / ".pio/libdeps/wt32-sc01-plus-test/ArduinoJson/src"
source = r'''
#include "local_store_ram.h"
#include "services/local_import.h"
#include "services/local_storage.h"
#include "services/local_store_internal.h"
#include <cassert>
#include <cstdio>
#include <cstring>

static SimCard g_sim;
static LsIo g_io;
static LsStore g_st;
static LsArchiveIndex g_arch;
static LsStorage g_dev;

static void pump() {
  for (int i = 0; i < 8000; i++) {
    const bool dirty = g_dev.store && g_dev.store->seq > g_dev.last_stand_seq;
    const bool busy = g_dev.loading || g_dev.wr_phase != LS_WR_IDLE || g_dev.force_write || dirty;
    if (!busy) break;
    lsStorageStep(&g_dev, true, (uint32_t)(3000 + i * 5));
  }
}

struct MemIn { const char* p; size_t n; size_t pos; };
static size_t memRead(void* ctx, char* buf, size_t cap) {
  MemIn* m = (MemIn*)ctx;
  size_t left = m->n - m->pos;
  if (left > cap) left = cap;
  memcpy(buf, m->p + m->pos, left);
  m->pos += left;
  return left;
}
static bool memRewind(void* ctx) { ((MemIn*)ctx)->pos = 0; return true; }

static const char* JSON_OK = R"JSON({
 "format_version": 2, "inventory_id": "7K3M9QPX", "exported_at": 1734000000,
 "vendors": [{"id": 7, "name": "Bambu Lab", "empty_spool_weight": 196,
              "extra": {"ss_key": "KEYV0007"}}],
 "filaments": [{"id": 3, "name": "Matte Black", "material": "PLA", "density": 1.24,
                "diameter": 1.75, "weight": 1000, "spool_weight": 196,
                "vendor": {"id": 7}, "extra": {"ss_key": "KEYF0003"}}],
 "spools": [{"id": 12, "remaining_weight": 800, "initial_weight": 1000,
             "spool_weight": 196, "archived": false, "location": "Shelf A",
             "filament": {"id": 3}, "extra": {"ss_key": "KEY00012"},
             "tags": [{"uid": "04:AA:BB:CC:DD:EE:01", "format": "ntag"}]}],
 "field_definitions": [{"id": 1, "target": "spool", "key": "ss_key", "name": "Key",
                        "field_type": "text", "default_value": "\"\""}],
 "archive": [
   {"id": 100, "remaining_weight": 500, "initial_weight": 1000, "archived": true,
    "location": "Box", "extra": {"ss_key": "AR000001"},
    "filament": {"id": 3, "name": "Old PLA", "material": "PLA", "density": 1.24,
                 "diameter": 1.75, "vendor": {"id": 7, "name": "Bambu Lab"},
                 "extra": {"ss_key": "KEYF0003"}}},
   {"id": 101, "remaining_weight": 0, "initial_weight": 1000, "archived": true,
    "extra": {"ss_key": "AR000002"},
    "filament": {"id": 3, "name": "Old PLA", "material": "PLA"}}
 ]
})JSON";

int main() {
  simArmCut(&g_sim, -1, false);
  g_sim.card_present = 1;
  simBind(&g_io, &g_sim);
  assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0x123456789AULL, &g_dev) == LS_OK);
  pump();

  char err[96];
  LsImportIn in = { JSON_OK, strlen(JSON_OK), &g_dev, err, sizeof(err) };
  LsStore* ns = nullptr;
  assert(localImportFromJson(in, &ns) == LS_OK);
  assert(ns != nullptr);
  assert(lsStoreFindSpoolById(ns, 12) >= 0);
  assert(lsStoreFindVendorById(ns, 7) >= 0);
  assert(lsStoreFindFilamentById(ns, 3) >= 0);
  assert(lsStoreFindSpoolByTag(ns, "04aabbccddee01") >= 0);
  assert(g_arch.count == 2);
  // Archive entries were written to the archive file with filament and maker.
  LsSpoolRec sp; LsFilamentRec fil; LsVendorRec ven;
  assert(lsStorageArchiveRead(&g_dev, 0, sp, fil, ven) == LS_OK);
  assert(sp.id == 100 && sp.archived == 1 && strcmp(sp.ss_key, "AR000001") == 0);
  assert(fil.id == 3 && strcmp(fil.name, "Old PLA") == 0);
  assert(ven.id == 7 && strcmp(ven.name, "Bambu Lab") == 0);
  assert(lsStorageArchiveRead(&g_dev, 1, sp, fil, ven) == LS_OK);
  assert(sp.id == 101 && strcmp(sp.ss_key, "AR000002") == 0);
  // The staged files are not active before the new stand is verified.
  uint8_t ihdr[LS_ARCHIVE_INDEX_HEADER_BYTES];
  assert(g_io.file_read(g_io.ctx, LS_PATH_ARCHIVE_INDEX, 0, ihdr, sizeof(ihdr)));
  assert(lsGetU32(ihdr) == LS_ARCHIVE_INDEX_MAGIC);
  assert(lsGetU32(ihdr + 8) == 0);
  // The import becomes a new stand; the old one stays valid until verified.
  assert(lsStorageImportBegin(&g_dev, ns));
  pump();
  assert(g_dev.store == ns);
  assert(g_dev.wr_phase == LS_WR_IDLE);
  assert(ns->seq >= 1 && ns->marks_complete_from == ns->seq);
  // Commit moved the staged index into place: header (count=2), then both entries.
  assert(g_io.file_read(g_io.ctx, LS_PATH_ARCHIVE_INDEX, 0, ihdr, sizeof(ihdr)));
  assert(lsGetU32(ihdr) == LS_ARCHIVE_INDEX_MAGIC);
  assert(lsGetU32(ihdr + 8) == 2);
  uint8_t ibuf[2 * LS_ARCHIVE_INDEX_BYTES];
  assert(g_io.file_read(g_io.ctx, LS_PATH_ARCHIVE_INDEX, LS_ARCHIVE_INDEX_HEADER_BYTES,
                        ibuf, sizeof(ibuf)));
  LsArchiveIndexEntry e0, e1;
  memcpy(&e0, ibuf, LS_ARCHIVE_INDEX_BYTES);
  assert(e0.spool_id == 100);
  memcpy(&e1, ibuf + LS_ARCHIVE_INDEX_BYTES, LS_ARCHIVE_INDEX_BYTES);
  assert(e1.spool_id == 101);

  // Streaming import yields the same store and archive from a seekable source.
  {
    MemIn mi = { JSON_OK, strlen(JSON_OK), 0 };
    LsImportStream stream = { &mi, memRead, memRewind };
    LsStore* ns2 = nullptr;
    assert(localImportFromStream(stream, &g_dev, err, sizeof(err), &ns2) == LS_OK);
    assert(ns2 != nullptr);
    assert(lsStoreFindSpoolById(ns2, 12) >= 0);
    assert(lsStoreFindVendorById(ns2, 7) >= 0);
    assert(lsStoreFindFilamentById(ns2, 3) >= 0);
    assert(g_arch.count == 2);
    LsSpoolRec asp; LsFilamentRec afil; LsVendorRec aven;
    assert(lsStorageArchiveRead(&g_dev, 1, asp, afil, aven) == LS_OK);
    assert(asp.id == 101 && strcmp(asp.ss_key, "AR000002") == 0);
    // Finish the staged stream import like the device glue does.
    assert(lsStorageImportBegin(&g_dev, ns2));
    pump();
    assert(g_dev.store == ns2 && !g_dev.import_archive);
    // Missing required lists, truncation and trailing garbage are refused.
    const char* no_lists = "{\"format_version\":2,\"inventory_id\":\"7K3M9QPX\"}";
    mi = MemIn{ no_lists, strlen(no_lists), 0 };
    ns2 = nullptr;
    assert(localImportFromStream(stream, &g_dev, err, sizeof(err), &ns2) != LS_OK);
    assert(strcmp(err, "lists") == 0 && ns2 == nullptr);
    const char* cut = strstr(JSON_OK, "\"archive\"");
    assert(cut != nullptr);
    mi = MemIn{ JSON_OK, (size_t)(cut - JSON_OK), 0 };
    ns2 = nullptr;
    assert(localImportFromStream(stream, &g_dev, err, sizeof(err), &ns2) != LS_OK);
    assert(ns2 == nullptr);
    const char* garbage = "{\"format_version\":2,\"inventory_id\":\"7K3M9QPX\",\"vendors\":[],\"filaments\":[],\"spools\":[]} x";
    mi = MemIn{ garbage, strlen(garbage), 0 };
    ns2 = nullptr;
    assert(localImportFromStream(stream, &g_dev, err, sizeof(err), &ns2) != LS_OK);
    assert(ns2 == nullptr);
  }

  // Invalid files answer LS-13 style messages with field and entry.
  const char* bad_ver = R"({"format_version":3,"inventory_id":"7K3M9QPX","vendors":[],"filaments":[],"spools":[]})";
  in.json = bad_ver; in.len = strlen(bad_ver);
  ns = nullptr;
  assert(localImportFromJson(in, &ns) != LS_OK);
  assert(strcmp(err, "format_version") == 0 && ns == nullptr);
  const char* bad_spool = R"({"format_version":2,"inventory_id":"7K3M9QPX","vendors":[],"filaments":[],"spools":[{"remaining_weight":1}]})";
  in.json = bad_spool; in.len = strlen(bad_spool);
  assert(localImportFromJson(in, &ns) != LS_OK);
  assert(strcmp(err, "spool.id: entry 1") == 0 && ns == nullptr);
  const char* bad_arch = R"({"format_version":2,"inventory_id":"7K3M9QPX","vendors":[],"filaments":[],"spools":[],"archive":[{"remaining_weight":1}]})";
  in.json = bad_arch; in.len = strlen(bad_arch);
  assert(localImportFromJson(in, &ns) != LS_OK);
  assert(strcmp(err, "archive.id: entry 1") == 0 && ns == nullptr);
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
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "src"), "-I", str(root / "test"),
                    "-I", str(stub), "-I", str(arj),
                    str(cpp),
                    str(root / "src/services/local_import.cpp"),
                    str(root / "src/services/local_import_stream.cpp"),
                    str(root / "src/services/local_storage.cpp"),
                    str(root / "src/services/local_storage_archive.cpp"),
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/local_store_entries.cpp"),
                    str(root / "src/services/local_store.cpp"),
                    str(root / "src/services/local_store_state.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local import: ok")
