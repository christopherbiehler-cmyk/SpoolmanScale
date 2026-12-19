"""Host test: archive operations on the RAM card (services/local_archive.cpp):
archive moves a spool into the archive file and removes it from active,
restore brings it back, delete removes it from the archive, a full archive is
LS-18, the export lists archived spools, and the power-cut reconcile decides
by rev_seq. Also the JSON export writer (services/local_export.cpp)."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "local_store_ram.h"
#include "services/local_archive.h"
#include "services/local_export.h"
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
  for (int i = 0; i < 4000; i++) {
    const bool dirty = g_dev.store && g_dev.store->seq > g_dev.last_stand_seq;
    const bool busy = g_dev.loading || g_dev.wr_phase != LS_WR_IDLE || g_dev.force_write || dirty;
    if (!busy) break;
    lsStorageStep(&g_dev, true, (uint32_t)(2000 + i * 5));
  }
}

static LsSpoolRec makeSpool(uint32_t id, const char* key, uint32_t rev) {
  LsSpoolRec s = {};
  s.id = id;
  strcpy(s.ss_key, key);
  s.rev_seq = rev;
  s.valid = LS_SPV_FILAMENT | LS_SPV_USED | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
  s.filament_id = 3;
  s.used_weight = 800.0f;
  s.initial_weight = 1000.0f;
  s.spool_weight = 196.0f;
  strcpy(s.location, "Shelf A");
  return s;
}

static char g_json[8192];
static size_t g_json_len = 0;
static bool collect(void* ctx, const char* data, size_t len) {
  (void)ctx;
  if (g_json_len + len + 1 >= sizeof(g_json)) return false;
  memcpy(g_json + g_json_len, data, len);
  g_json_len += len;
  g_json[g_json_len] = 0;
  return true;
}

int main() {
  simArmCut(&g_sim, -1, false);
  g_sim.card_present = 1;
  simBind(&g_io, &g_sim);
  assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0x123456789AULL, &g_dev) == LS_OK);
  pump();

  LsVendorRec v = {};
  v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  LsFilamentRec f = {};
  f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.name, "Matte Black"); strcpy(f.material, "PLA");
  assert(lsStoreAddFilament(&g_st, f) == LS_OK);
  assert(lsStoreAddSpool(&g_st, makeSpool(12, "KEY00012", 1)) == LS_OK);

  char out[256];
  // Archive: moved into archive file + index, gone from the active store.
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  assert(strstr(out, "\"archived\":true") != nullptr);
  assert(g_arch.count == 1);
  assert(lsStoreFindSpoolById(&g_st, 12) < 0);
  // Export lists it.
  g_json_len = 0;
  assert(lsArchiveExportJson(&g_dev, collect, nullptr));
  assert(strstr(g_json, "KEY00012") != nullptr && strstr(g_json, "\"archived\":true") != nullptr);

  // Archive again: not found in active.
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 404);

  // Restore: back in the active store, archive empty again.
  assert(lsArchiveOp(&g_dev, 12, 2, out, sizeof(out)) == 200);
  assert(g_arch.count == 0);
  assert(lsStoreFindSpoolById(&g_st, 12) >= 0);

  // Archive then permanent delete from the archive.
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  assert(g_arch.count == 1);
  assert(lsArchiveOp(&g_dev, 12, 3, out, sizeof(out)) == 200);
  assert(g_arch.count == 0);
  assert(lsStoreFindSpoolById(&g_st, 12) < 0);

  // Full archive (2000): LS-18, data untouched.
  assert(lsStoreAddSpool(&g_st, makeSpool(13, "KEY00013", 2)) == LS_OK);
  g_arch.count = LS_MAX_ARCHIVE_SPOOLS;
  assert(lsArchiveOp(&g_dev, 13, 1, out, sizeof(out)) == 422);
  assert(strstr(out, "LS-18") != nullptr);
  assert(lsStoreFindSpoolById(&g_st, 13) >= 0);
  g_arch.count = 0;

  // Reconcile after a power cut: active newer than archive -> archive entry goes;
  // archive newer than active -> active spool goes.
  {
    LsSpoolRec a = makeSpool(20, "KEY00020", 5);
    assert(lsStoreAddSpool(&g_st, a) == LS_OK);
    LsSpoolRec old = a; old.rev_seq = 3;
    assert(lsArchiveIndexAdd(&g_arch, old) == LS_OK);
    assert(lsArchiveReconcile(&g_dev));
    assert(g_arch.count == 0);
    assert(lsStoreFindSpoolById(&g_st, 13) >= 0);
  }
  {
    assert(lsStoreAddSpool(&g_st, makeSpool(21, "KEY00021", 2)) == LS_OK);
    LsSpoolRec newer = makeSpool(21, "KEY00021", 7);
    assert(lsArchiveIndexAdd(&g_arch, newer) == LS_OK);
    assert(lsArchiveReconcile(&g_dev));
    assert(lsStoreFindSpoolById(&g_st, 21) < 0);
    assert(g_arch.count == 1);
  }
  return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "t.cpp"
    binary = Path(tmp) / "t"
    cpp.write_text(source)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-I", str(root / "src"), "-I", str(root / "test"),
                    str(cpp),
                    str(root / "src/services/local_storage.cpp"),
                    str(root / "src/services/local_storage_archive.cpp"),
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/local_store_entries.cpp"),
                    str(root / "src/services/local_store.cpp"),
                    str(root / "src/services/local_store_state.cpp"),
                    str(root / "src/services/local_archive.cpp"),
                    str(root / "src/services/local_spoolman_json.cpp"),
                    str(root / "src/services/local_export.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local archive: ok")
