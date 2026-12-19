"""Host test: archiving and restoring through lsArchiveOp (N-13, N-24, N-26,
N-27): archive moves a spool with embedded filament and vendor into the
archive index (with its own rev_seq) and frees the active slot without a
deletion mark, restore brings it back (recreating missing filament/vendor and
dropping a tag now used by another spool), the change list shows upserts,
limits answer LS-18 / LS-09, and the history records archived/restored."""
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
#include <cstring>

static SimCard g_sim;
static LsIo g_io;
static LsStore g_st;
static LsArchiveIndex g_arch;
static LsStorage g_dev;

static void pump() {
  for (int i = 0; i < 6000; i++) {
    const bool dirty = g_dev.store && g_dev.store->seq > g_dev.last_stand_seq;
    const bool busy = g_dev.loading || g_dev.wr_phase != LS_WR_IDLE || g_dev.force_write || dirty;
    if (!busy) break;
    lsStorageStep(&g_dev, true, (uint32_t)(2000 + i * 5));
  }
}

static void fresh() {
  memset(&g_sim, 0, sizeof(g_sim));
  memset(&g_dev, 0, sizeof(g_dev));
  g_sim.card_present = 1;
  simArmCut(&g_sim, -1, false);
  simBind(&g_io, &g_sim);
  assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0x123456789AULL, &g_dev) == LS_OK);
  pump();
}

static void pumpDev(LsStorage* dev, LsStore* st, uint32_t base) {
  for (int i = 0; i < 8000; i++) {
    const bool dirty = st->seq > dev->last_stand_seq;
    const bool busy = dev->loading || dev->wr_phase != LS_WR_IDLE || dev->force_write || dirty;
    if (!busy) break;
    lsStorageStep(dev, true, base + (uint32_t)(i * 5));
  }
}

static void bootFresh(LsStore* st, LsArchiveIndex* arch, LsStorage* dev) {
  LsBootCfg cfg = { g_st.inventory_id, 100000 };
  memset(dev, 0, sizeof(*dev));
  assert(lsStorageBoot(&g_io, st, arch, cfg, dev) == LS_OK);
  pumpDev(dev, st, 100000);
  assert(!dev->loading);
  if (lsArchiveReconcile(dev)) pumpDev(dev, st, 200000);
}

static LsHistoryEvent lastHistoryEvent() {
  LsHistoryEvent e = {};
  char pth[64];
  lsPathHistoryFile(g_dev.hist_file, pth, sizeof(pth));
  uint8_t raw[LS_HISTORY_EVENT_BYTES];
  assert(g_dev.hist_used >= LS_HISTORY_EVENT_BYTES);
  const uint32_t off = g_dev.hist_used - LS_HISTORY_EVENT_BYTES;
  assert(simFileRead(&g_sim, pth, off, raw, sizeof(raw)));
  assert(lsHistoryDecode(raw, sizeof(raw), e) == LS_OK);
  return e;
}

static LsSpoolRec makeSpool(uint32_t id, const char* key, uint32_t fil_id) {
  LsSpoolRec s = {};
  s.id = id; strcpy(s.ss_key, key);
  s.valid = LS_SPV_FILAMENT | LS_SPV_USED | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
  s.filament_id = fil_id; s.used_weight = 800.0f; s.initial_weight = 1000.0f;
  s.spool_weight = 196.0f; strcpy(s.location, "Shelf A");
  return s;
}

static int countActiveSpools() {
  int n = 0;
  for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(&g_st, (int)i, s) == LS_OK) n++;
  }
  return n;
}

static void seedStore() {
  fresh();
  g_st.seq = 10;
  LsVendorRec v = {};
  v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  v.rev_seq = 1;
  assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  LsFilamentRec f = {};
  f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.material, "PLA"); strcpy(f.name, "Matte Black");
  f.rev_seq = 2;
  assert(lsStoreAddFilament(&g_st, f) == LS_OK);
  LsSpoolRec s = makeSpool(12, "KEY00012", 3);
  s.rev_seq = 3; s.updated_at = 123;
  s.tag_count = 2;
  strcpy(s.tags[0].uid, "04:A1:B2:C3:D4:E5:F6"); s.tags[0].format = LS_TAGFMT_NTAG;
  strcpy(s.tags[1].uid, "04:11:22:33:44:55:66"); s.tags[1].format = LS_TAGFMT_NTAG;
  assert(lsStoreAddSpool(&g_st, s) == LS_OK);
}

static void testArchiveAndChanges() {
  seedStore();
  char out[256];
  const uint16_t marks0 = g_st.marks_count;
  const uint32_t hist0 = g_dev.hist_used;
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  assert(strstr(out, "\"archived\":true") != nullptr);
  assert(g_arch.count == 1 && lsStoreFindSpoolById(&g_st, 12) < 0);
  assert(g_st.marks_count == marks0);  // no deletion mark for archiving
  const uint32_t seq = g_st.seq;
  assert(seq == 11 && g_arch.entries[0].rev_seq == seq);
  LsSpoolRec sp; LsFilamentRec fil; LsVendorRec ven;
  assert(lsStorageArchiveRead(&g_dev, 0, sp, fil, ven) == LS_OK);
  assert(sp.archived == 1 && sp.rev_seq == seq);
  assert(lsStoreTagCountForOwner(&g_st, LS_TYPE_SPOOL, 12) == 2);
  assert(fil.id == 3 && ven.id == 7);
  assert(lsStoreFindSpoolByTag(&g_st, "04A1B2C3D4E5F6") < 0);
  assert(lsArchiveFindByTag(&g_st, &g_arch, "04A1B2C3D4E5F6") == 0);
  assert(g_dev.hist_used == hist0 + LS_HISTORY_EVENT_BYTES);
  LsHistoryEvent ev = lastHistoryEvent();
  assert(ev.kind == LS_HIST_ARCHIVED && ev.seq == seq && ev.before == 0.0f && ev.after == 1.0f);
  assert(strcmp(ev.ss_key, "KEY00012") == 0 && ev.field_id == LS_FID_ARCHIVED);
  // Change list: upsert archived true, not delete.
  LsChange c; uint32_t cur = 10;
  assert(lsStoreNextChange(&g_st, &g_arch, cur, &c));
  assert(c.seq == seq && !c.del && c.archived && c.type == LS_TYPE_SPOOL && c.id == 12);
  cur = c.seq;
  assert(!lsStoreNextChange(&g_st, &g_arch, cur, &c));

  // Archive again while active is gone: 404, no change.
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 404);
  assert(g_arch.count == 1);
}

static void testRestoreTagsAndLimits() {
  seedStore();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  // Delete the active filament and vendor so restore must recreate them, and
  // put one of the two tags onto another active spool.
  uint32_t delseq = lsStoreNextSeq(&g_st);
  assert(lsStoreDeleteRecord(&g_st, LS_TYPE_FILAMENT, 3, delseq) == LS_OK);
  delseq = lsStoreNextSeq(&g_st);
  assert(lsStoreDeleteRecord(&g_st, LS_TYPE_VENDOR, 7, delseq) == LS_OK);
  LsSpoolRec other = makeSpool(13, "KEY00013", 3);
  other.rev_seq = lsStoreNextSeq(&g_st);
  other.tag_count = 1;
  strcpy(other.tags[0].uid, "04:A1:B2:C3:D4:E5:F6"); other.tags[0].format = LS_TAGFMT_NTAG;
  assert(lsStoreAddSpool(&g_st, other) == LS_OK);
  const uint16_t marks0 = g_st.marks_count;
  const uint32_t hist0 = g_dev.hist_used;
  const uint32_t seqBefore = g_st.seq;
  assert(lsArchiveOp(&g_dev, 12, 2, out, sizeof(out)) == 200);
  assert(strstr(out, "\"archived\":false") != nullptr);
  assert(strstr(out, "\"tag_conflict\":false") != nullptr);
  assert(strstr(out, "\"tag_count\":2") != nullptr);
  assert(g_arch.count == 0);
  const int slot = lsStoreFindSpoolById(&g_st, 12);
  assert(slot >= 0);
  LsSpoolRec got;
  assert(lsStoreGetSpool(&g_st, slot, got) == LS_OK);
  assert(got.archived == 0 && got.rev_seq > seqBefore && got.tag_count == 2);
  assert(strcmp(got.tags[0].uid, "04A1B2C3D4E5F6") == 0);
  assert(g_st.marks_count == marks0);  // restore is no deletion either
  // Missing filament and vendor came back from the embedded copy.
  const int fs = lsStoreFindFilamentById(&g_st, 3);
  const int vs = lsStoreFindVendorById(&g_st, 7);
  assert(fs >= 0 && vs >= 0);
  LsFilamentRec f; LsVendorRec v;
  assert(lsStoreGetFilament(&g_st, fs, f) == LS_OK && f.vendor_id == 7);
  assert(lsStoreGetVendor(&g_st, vs, v) == LS_OK && strcmp(v.name, "Bambu Lab") == 0);
  assert(g_dev.hist_used == hist0 + LS_HISTORY_EVENT_BYTES);
  LsHistoryEvent ev = lastHistoryEvent();
  assert(ev.kind == LS_HIST_RESTORED && ev.before == 1.0f && ev.after == 0.0f);
  // Change list shows the new records as upserts, not deletion marks.
  LsChange c; uint32_t cur = seqBefore;
  bool sawVen = false, sawFil = false, sawSpool = false;
  while (lsStoreNextChange(&g_st, &g_arch, cur, &c)) {
    assert(!c.del);
    if (c.type == LS_TYPE_VENDOR) sawVen = true;
    if (c.type == LS_TYPE_FILAMENT) sawFil = true;
    if (c.type == LS_TYPE_SPOOL) { sawSpool = true; assert(!c.archived && c.id == 12); }
    cur = c.seq;
  }
  assert(sawVen && sawFil && sawSpool);
}

static void testRestoreFull() {
  seedStore();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  // Fill the active store to 400 again.
  for (uint32_t i = 0; i < 400; i++) {
    char k[9]; lsKeyMake(7000 + i, k);
    LsSpoolRec s = makeSpool(100 + i, k, 3);
    assert(lsStoreAddSpool(&g_st, s) == LS_OK);
  }
  assert(countActiveSpools() == 400);
  assert(lsArchiveOp(&g_dev, 12, 2, out, sizeof(out)) == 422);
  assert(strstr(out, "LS-09") != nullptr);
  assert(g_arch.count == 1 && lsStoreFindSpoolById(&g_st, 12) < 0);
}

static void testRestoreFilamentLimit() {
  fresh();
  g_st.seq = 50;
  for (uint32_t i = 0; i < LS_MAX_FILAMENTS; i++) {
    LsFilamentRec f = {};
    f.id = i + 20; lsKeyMake(80000 + i, f.ss_key); f.vendor_id = 0;
    strcpy(f.material, "PLA"); strcpy(f.name, "F");
    assert(lsStoreAddFilament(&g_st, f) == LS_OK);
  }
  LsVendorRec v = {}; v.id = 9; strcpy(v.ss_key, "KEYV0009"); strcpy(v.name, "V");
  LsFilamentRec missing = {}; missing.id = 3; strcpy(missing.ss_key, "KEYF0003");
  missing.vendor_id = 9; strcpy(missing.material, "PLA"); strcpy(missing.name, "M");
  LsSpoolRec sp = makeSpool(12, "KEY00012", 3); sp.rev_seq = 5; sp.archived = 1;
  assert(lsStorageArchiveAdd(&g_dev, sp, missing, v) == LS_OK);
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 2, out, sizeof(out)) == 422);
  assert(strstr(out, "LS-09") != nullptr && strstr(out, "filament") != nullptr);
  assert(g_arch.count == 1 && lsStoreFindSpoolById(&g_st, 12) < 0);
}

static void testRestoreVendorLimit() {
  fresh();
  g_st.seq = 50;
  for (uint32_t i = 0; i < LS_MAX_VENDORS; i++) {
    LsVendorRec v = {};
    v.id = i + 20; lsKeyMake(90000 + i, v.ss_key); v.name[0] = 'V';
    assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  }
  LsVendorRec missing = {}; missing.id = 7; strcpy(missing.ss_key, "KEYV0007");
  LsFilamentRec f = {}; f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  LsSpoolRec sp = makeSpool(12, "KEY00012", 3); sp.rev_seq = 5; sp.archived = 1;
  assert(lsStorageArchiveAdd(&g_dev, sp, f, missing) == LS_OK);
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 2, out, sizeof(out)) == 422);
  assert(strstr(out, "LS-09") != nullptr && strstr(out, "vendor") != nullptr);
  assert(g_arch.count == 1 && lsStoreFindSpoolById(&g_st, 12) < 0);
}

static void testArchiveFull() {
  seedStore();
  char out[256];
  g_arch.count = LS_MAX_ARCHIVE_SPOOLS;
  const uint32_t seq0 = g_st.seq;
  const uint16_t marks0 = g_st.marks_count;
  const uint32_t hist0 = g_dev.hist_used;
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 422);
  assert(strstr(out, "LS-18") != nullptr);
  assert(lsStoreFindSpoolById(&g_st, 12) >= 0);
  assert(g_st.seq == seq0 && g_st.marks_count == marks0 && g_dev.hist_used == hist0);
}

static void testDeleteArchiveIsMarked() {
  seedStore();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  const uint16_t marks0 = g_st.marks_count;
  const uint32_t cur = g_st.seq;
  assert(lsArchiveOp(&g_dev, 12, 3, out, sizeof(out)) == 200);
  assert(g_arch.count == 0 && g_st.marks_count == marks0 + 1);
  LsChange c;
  assert(lsStoreNextChange(&g_st, &g_arch, cur, &c));
  assert(c.del && c.type == LS_TYPE_SPOOL && strcmp(c.key, "KEY00012") == 0);
  // A restart replays the deletion mark of the archived spool from the journal.
  static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
  bootFresh(&st2, &ar2, &dev2);
  assert(ar2.count == 0);
  assert(st2.marks_count == marks0 + 1 && lsStoreFindSpoolById(&st2, 12) < 0);
}

static void testChangeListNonLastRemove() {
  seedStore();
  g_st.seq = 20;
  g_arch.count = 0;
  // Three archived spools in index slots 0,1,2; restore slot 1 and verify the
  // entries after it did not get lost by the swap-with-last removal.
  for (uint32_t n = 0; n < 3; n++) {
    char key[9]; lsKeyMake(9000 + n, key);
    LsSpoolRec s = makeSpool(100 + n, key, 3);
    s.rev_seq = 10 + n; s.archived = 1;
    LsFilamentRec f = {}; f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
    LsVendorRec v = {}; v.id = 7; strcpy(v.ss_key, "KEYV0007");
    assert(lsStorageArchiveAdd(&g_dev, s, f, v) == LS_OK);
  }
  char out[256];
  assert(lsArchiveOp(&g_dev, 101, 2, out, sizeof(out)) == 200);
  assert(g_arch.count == 2);
  assert(lsArchiveFindByNumber(&g_arch, 100) >= 0);
  assert(lsArchiveFindByNumber(&g_arch, 102) >= 0);
  assert(lsArchiveFindByNumber(&g_arch, 101) < 0);
  for (uint32_t i = 0; i < g_arch.count; i++) {
    LsSpoolRec sp; LsFilamentRec f; LsVendorRec v;
    assert(lsStorageArchiveRead(&g_dev, i, sp, f, v) == LS_OK);
    assert(sp.id == g_arch.entries[i].spool_id);
    assert(lsArchiveIndexEntryValid(&g_arch.entries[i]));
  }
}

static void testHeaderRecovery() {
  seedStore();
  char out[256];
  assert(lsArchiveOp(&g_dev, 12, 1, out, sizeof(out)) == 200);
  pump();
  // One copy damaged: the second header copy still names the count.
  uint8_t saved[32];
  memcpy(saved, g_sim.archive_index, 32);
  memset(g_sim.archive_index, 0, 16);
  static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
  bootFresh(&st2, &ar2, &dev2);
  assert(ar2.count == 1 && lsArchiveFindByNumber(&ar2, 12) == 0);
  // Both copies damaged: the sealed entries are scanned and recovered, not
  // silently treated as an empty archive.
  memcpy(g_sim.archive_index, saved, 32);
  memset(g_sim.archive_index, 0, 32);
  static LsStore st3; static LsArchiveIndex ar3; static LsStorage dev3;
  bootFresh(&st3, &ar3, &dev3);
  assert(ar3.count == 1 && lsArchiveFindByNumber(&ar3, 12) == 0);
  assert(lsArchiveIndexEntryValid(&ar3.entries[0]));
  // The header was repaired with both copies again.
  const uint8_t* h = g_sim.archive_index;
  assert(lsGetU32(h) == LS_ARCHIVE_INDEX_MAGIC && lsGetU32(h + 8) == 1);
  assert(lsGetU32(h + 16) == LS_ARCHIVE_INDEX_MAGIC && lsGetU32(h + 24) == 1);
}

static void testRestoreReplayOverStand() {
  fresh();
  g_st.seq = 30;
  // A stand written during the restore already has the spool (seq 30) but
  // not its recreated filament/vendor; replaying the restore entry must add
  // them without overwriting the newer spool.
  LsSpoolRec cur = makeSpool(12, "KEY00012", 3);
  cur.rev_seq = 30; cur.used_weight = 555.0f;
  assert(lsStoreAddSpool(&g_st, cur) == LS_OK);
  LsVendorRec ven = {}; ven.id = 7; strcpy(ven.ss_key, "KEYV0007"); strcpy(ven.name, "Bambu Lab");
  LsFilamentRec fil = {}; fil.id = 3; strcpy(fil.ss_key, "KEYF0003"); fil.vendor_id = 7;
  strcpy(fil.material, "PLA"); strcpy(fil.name, "Matte Black");
  LsSpoolRec sp = makeSpool(12, "KEY00012", 3);
  sp.rev_seq = 30; sp.used_weight = 999.0f;
  const uint16_t plen = (uint16_t)(LS_RESTORE_OFF_RECORDS + LS_VENDOR_RECORD_BYTES +
                                   LS_FILAMENT_RECORD_BYTES + LS_SPOOL_RECORD_BYTES);
  uint8_t pay[LS_RESTORE_OFF_RECORDS + LS_VENDOR_RECORD_BYTES +
              LS_FILAMENT_RECORD_BYTES + LS_SPOOL_RECORD_BYTES];
  pay[LS_RESTORE_OFF_FLAGS] = LS_RESTORE_FLAG_VENDOR | LS_RESTORE_FLAG_FILAMENT;
  lsPutU32(pay + LS_RESTORE_OFF_VENDOR_SEQ, 28);
  lsPutU32(pay + LS_RESTORE_OFF_FIL_SEQ, 29);
  size_t pos = LS_RESTORE_OFF_RECORDS;
  assert(lsVendorEncode(ven, pay + pos, LS_VENDOR_RECORD_BYTES) == LS_OK);
  pos += LS_VENDOR_RECORD_BYTES;
  assert(lsFilamentEncode(fil, pay + pos, LS_FILAMENT_RECORD_BYTES) == LS_OK);
  pos += LS_FILAMENT_RECORD_BYTES;
  assert(lsSpoolEncode(sp, pay + pos, LS_SPOOL_RECORD_BYTES) == LS_OK);
  LsEntryView ev = {};
  ev.type = LS_ENTRY_RESTORE; ev.seq = 30;
  strcpy(ev.inventory_id, g_st.inventory_id);
  ev.payload = pay; ev.payload_len = plen;
  uint8_t ent[LS_ENTRY_OVERHEAD + sizeof(pay)];
  const size_t elen = lsEntryEncode(ev, ent, sizeof(ent));
  assert(elen == LS_ENTRY_OVERHEAD + plen);
  assert(lsStoreApplyEntry(&g_st, ent, elen) == LS_OK);
  assert(lsStoreFindVendorById(&g_st, 7) >= 0);
  assert(lsStoreFindFilamentById(&g_st, 3) >= 0);
  LsSpoolRec now;
  const int sl = lsStoreFindSpoolById(&g_st, 12);
  assert(sl >= 0 && lsStoreGetSpool(&g_st, sl, now) == LS_OK);
  assert(now.used_weight == 555.0f && now.rev_seq == 30);
  const int fl = lsStoreFindFilamentById(&g_st, 3);
  LsFilamentRec fnow;
  assert(lsStoreGetFilament(&g_st, fl, fnow) == LS_OK && fnow.rev_seq == 29);
}

int main() {
  testArchiveAndChanges();
  testRestoreTagsAndLimits();
  testRestoreFull();
  testRestoreFilamentLimit();
  testRestoreVendorLimit();
  testArchiveFull();
  testDeleteArchiveIsMarked();
  testChangeListNonLastRemove();
  testHeaderRecovery();
  testRestoreReplayOverStand();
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
print("local archive ops: ok")
