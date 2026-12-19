"""Host test: power cut before EVERY mutating step (flash write, card write)
of archiving and restoring, clean and half-written. After each cut a fresh
boot plus the loop's reconcile must yield a readable inventory where the
spool is either active or archived (never both, never lost), every archive
index entry is sealed and points to its own record, and no deletion mark was
created for archive/restore."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "local_store_ram.h"
#include "services/local_archive.h"
#include "services/local_changes.h"
#include "services/local_storage.h"
#include "services/local_store_internal.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static SimCard g_sim;
static LsIo g_io;
static LsStore g_st;
static LsArchiveIndex g_arch;
static LsStorage g_dev;
static SimCard* g_bk_sim = nullptr;
static LsStore g_bk_st;
static LsArchiveIndex g_bk_arch;
static LsStorage g_bk_dev;
static LsStore g_b_st;
static LsArchiveIndex g_b_arch;
static LsStorage g_b_dev;
static char g_id[LS_INV_ID_CHARS + 1u];

static bool devBusy(const LsStorage* d, const LsStore* st) {
  const bool dirty = st->seq > d->last_stand_seq;
  return d->loading || d->wr_phase != LS_WR_IDLE || d->force_write || dirty;
}

static void pumpMain() {
  for (int i = 0; i < 8000; i++) {
    if (!devBusy(&g_dev, &g_st)) break;
    lsStorageStep(&g_dev, true, (uint32_t)(2000 + i * 5));
  }
}

static void pumpBoot() {
  for (int i = 0; i < 12000; i++) {
    if (!devBusy(&g_b_dev, &g_b_st)) break;
    lsStorageStep(&g_b_dev, true, (uint32_t)(100000 + i * 5));
  }
}

static LsSpoolRec makeSpool(uint32_t id, const char* key) {
  LsSpoolRec s = {};
  s.id = id; strcpy(s.ss_key, key);
  s.valid = LS_SPV_FILAMENT | LS_SPV_USED | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
  s.filament_id = 3; s.used_weight = 800.0f; s.initial_weight = 1000.0f;
  s.spool_weight = 196.0f;
  return s;
}

static void addVendorFilament() {
  LsVendorRec v = {}; v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  LsFilamentRec f = {}; f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.material, "PLA"); strcpy(f.name, "Matte Black");
  assert(lsStoreAddFilament(&g_st, f) == LS_OK);
}

static void snapshot() {
  if (!g_bk_sim) g_bk_sim = (SimCard*)malloc(sizeof(SimCard));
  assert(g_bk_sim);
  memcpy(g_bk_sim, &g_sim, sizeof(SimCard));
  g_bk_st = g_st; g_bk_arch = g_arch; g_bk_dev = g_dev;
}

static void restoreSnap() {
  memcpy(&g_sim, g_bk_sim, sizeof(SimCard));
  g_st = g_bk_st; g_arch = g_bk_arch; g_dev = g_bk_dev;
  g_dev.io = &g_io; g_dev.store = &g_st; g_dev.archive = &g_arch;
  simDisarm(&g_sim);
  g_sim.op_count = 0;
}

static bool archiveConsistent(const LsArchiveIndex* arch) {
  for (uint32_t i = 0; i < arch->count; i++) {
    const LsArchiveIndexEntry& e = arch->entries[i];
    if (!lsArchiveIndexEntryValid(&e)) return false;
    LsSpoolRec sp; LsFilamentRec f; LsVendorRec v;
    if (lsStorageArchiveRead(&g_b_dev, i, sp, f, v) != LS_OK) return false;
    if (sp.id != e.spool_id) return false;
    char ek[LS_KEY_CHARS + 1u];
    lsArchiveIndexEntryKey(&e, ek);
    if (strncmp(sp.ss_key, ek, LS_KEY_CHARS) != 0) return false;
  }
  return true;
}

static bool bootAfterCut() {
  memset(&g_b_dev, 0, sizeof(g_b_dev));
  LsBootCfg cfg = { g_id, 100000 };
  if (lsStorageBoot(&g_io, &g_b_st, &g_b_arch, cfg, &g_b_dev) != LS_OK) return false;
  pumpBoot();
  if (lsArchiveReconcile(&g_b_dev)) pumpBoot();
  return g_b_dev.boot_status == LS_OK && !g_b_dev.loading && archiveConsistent(&g_b_arch);
}

static bool noSpoolMarks() {
  for (uint16_t j = 0; j < g_b_st.marks_count; j++) {
    const LsDeleteMark& m = g_b_st.marks[(g_b_st.marks_head + j) % LS_DELETE_MARKS];
    if (m.type == LS_TYPE_SPOOL) return false;
  }
  return true;
}

static void setupBase() {
  memset(&g_sim, 0, sizeof(g_sim));
  memset(&g_dev, 0, sizeof(g_dev));
  g_sim.card_present = 1;
  simArmCut(&g_sim, -1, false);
  simBind(&g_io, &g_sim);
  assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0xABCDEF1234ULL, &g_dev) == LS_OK);
  pumpMain();
  addVendorFilament();
  g_st.seq = 10;
  LsSpoolRec s12 = makeSpool(12, "KEY00012");
  s12.rev_seq = 1;
  s12.tag_count = 1;
  strcpy(s12.tags[0].uid, "04:A1:B2:C3:D4:E5:F6");
  s12.tags[0].format = LS_TAGFMT_NTAG;
  assert(lsStoreAddSpool(&g_st, s12) == LS_OK);
  strcpy(g_id, g_st.inventory_id);
  pumpMain();
  simDisarm(&g_sim);
  g_sim.op_count = 0;
}

static void checkArchiveResult(bool* sawActive, bool* sawArchived) {
  const int slot = lsStoreFindSpoolById(&g_b_st, 12);
  const bool active = slot >= 0;
  const int ai = lsArchiveFindByNumber(&g_b_arch, 12);
  const bool archived = ai >= 0;
  assert(!(active && archived));
  assert(active || archived);
  assert(noSpoolMarks());
  if (archived) {
    assert(g_b_arch.count == 1);
    const uint32_t rev = g_b_arch.entries[ai].rev_seq;
    assert(rev == 11);  // archive operation seq
    assert(g_b_st.seq >= rev);
    LsSpoolRec sp; LsFilamentRec f; LsVendorRec v;
    assert(lsStorageArchiveRead(&g_b_dev, (uint32_t)ai, sp, f, v) == LS_OK);
    assert(sp.id == 12 && sp.archived == 1);
    assert(lsStoreTagCountForOwner(&g_b_st, LS_TYPE_SPOOL, 12) == 1);
    // The change list reports an upsert archived true, never a delete.
    LsChange c;
    assert(lsStoreNextChange(&g_b_st, &g_b_arch, 10, &c));
    assert(!c.del && c.archived && c.id == 12 && c.seq == 11);
  } else {
    assert(g_b_arch.count == 0);
    LsSpoolRec sp;
    assert(lsStoreGetSpool(&g_b_st, slot, sp) == LS_OK);
    assert(sp.archived == 0 && sp.rev_seq == 1);
  }
  if (active) *sawActive = true;
  if (archived) *sawArchived = true;
}

static void scenarioArchive() {
  setupBase();
  snapshot();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  const int total = g_sim.op_count;
  assert(total >= 4);
  restoreSnap();
  bool sawActive = false, sawArchived = false;
  for (int partial = 0; partial < 2; partial++) {
    for (int k = 0; k < total; k++) {
      restoreSnap();
      simArmCut(&g_sim, k, partial != 0);
      (void)lsArchiveOp(&g_dev, 12, 1, out, sizeof(out));
      simDisarm(&g_sim);
      assert(bootAfterCut());
      checkArchiveResult(&sawActive, &sawArchived);
    }
  }
  assert(sawActive && sawArchived);
}

static void setupRestoreBase() {
  setupBase();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  // A second archived spool in slot 1: restoring 12 removes slot 0 and swaps
  // slot 1 down, exercising the non-last removal path under power cuts.
  LsSpoolRec s14 = makeSpool(14, "KEY00014");
  s14.rev_seq = 20; s14.archived = 1;
  LsFilamentRec f = {}; f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  LsVendorRec v = {}; v.id = 7; strcpy(v.ss_key, "KEYV0007");
  assert(lsStorageArchiveAdd(&g_dev, s14, f, v) == LS_OK);
  g_st.seq = 20;
  pumpMain();
  // Delete the active filament and vendor so the restore has to recreate
  // them from the archived copy (inside the same restore entry).
  const uint32_t d1 = lsStoreNextSeq(&g_st);
  assert(lsStoreDeleteRecord(&g_st, LS_TYPE_FILAMENT, 3, d1) == LS_OK);
  const uint32_t d2 = lsStoreNextSeq(&g_st);
  assert(lsStoreDeleteRecord(&g_st, LS_TYPE_VENDOR, 7, d2) == LS_OK);
  pumpMain();
  simDisarm(&g_sim);
  g_sim.op_count = 0;
}

static void checkRestoreResult(bool* sawActive, bool* sawArchived) {
  const int slot = lsStoreFindSpoolById(&g_b_st, 12);
  const bool active = slot >= 0;
  const int ai = lsArchiveFindByNumber(&g_b_arch, 12);
  const bool archived = ai >= 0;
  assert(!(active && archived));
  assert(active || archived);
  assert(noSpoolMarks());
  assert(lsArchiveFindByNumber(&g_b_arch, 14) >= 0);  // the other stays
  if (archived) {
    assert(g_b_arch.count == 2);
    LsSpoolRec sp; LsFilamentRec f; LsVendorRec v;
    assert(lsStorageArchiveRead(&g_b_dev, (uint32_t)ai, sp, f, v) == LS_OK);
    assert(sp.id == 12);
    assert(lsStoreTagCountForOwner(&g_b_st, LS_TYPE_SPOOL, 12) == 1);
    assert(lsStoreFindFilamentById(&g_b_st, 3) < 0);  // restore not applied
    assert(lsStoreFindVendorById(&g_b_st, 7) < 0);
  } else {
    assert(g_b_arch.count == 1);
    LsSpoolRec sp;
    assert(lsStoreGetSpool(&g_b_st, slot, sp) == LS_OK);
    assert(sp.archived == 0 && sp.rev_seq >= 21);
    assert(g_b_st.seq >= sp.rev_seq);
    // Missing filament and vendor were recreated from the embedded copy.
    assert(lsStoreFindFilamentById(&g_b_st, 3) >= 0);
    assert(lsStoreFindVendorById(&g_b_st, 7) >= 0);
  }
  if (active) *sawActive = true;
  if (archived) *sawArchived = true;
}

static void scenarioRestore() {
  setupRestoreBase();
  snapshot();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 2, out, sizeof(out)) == 200);
  const int total = g_sim.op_count;
  assert(total >= 3);
  restoreSnap();
  bool sawActive = false, sawArchived = false;
  for (int partial = 0; partial < 2; partial++) {
    for (int k = 0; k < total; k++) {
      restoreSnap();
      simArmCut(&g_sim, k, partial != 0);
      (void)lsArchiveOp(&g_dev, 12, 2, out, sizeof(out));
      simDisarm(&g_sim);
      assert(bootAfterCut());
      checkRestoreResult(&sawActive, &sawArchived);
    }
  }
  assert(sawActive && sawArchived);
  free(g_bk_sim);
  g_bk_sim = nullptr;
}

int main() {
  scenarioArchive();
  scenarioRestore();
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
                    str(root / "src/services/local_changes.cpp"),
                    str(root / "src/services/local_spoolman_json.cpp"),
                    str(root / "src/services/local_export.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local archive powerfail: ok")
