"""Compile the local store archive logic: an archived spool keeps filament and
vendor embedded, the slim archive index answers a former tag lookup without
touching the archive record, an active spool wins over an archived one, the
archive full answer is LS-18, and a visible number is found current first and
then through the former numbers."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "services/local_store.h"
#include <cassert>
#include <cstring>

static LsStore g_store;
static LsArchiveIndex g_arch;
static uint8_t g_recbuf[LS_ARCHIVE_RECORD_BYTES];

static LsSpoolRec spool(uint32_t id, const char* key) {
  LsSpoolRec s = {};
  s.id = id;
  strcpy(s.ss_key, key);
  s.rev_seq = 50;
  s.updated_at = 12345;
  s.valid = LS_SPV_FILAMENT | LS_SPV_REMAINING;
  s.filament_id = 3;
  s.remaining_weight = 612.0f;
  strcpy(s.location, "Shelf A");
  return s;
}

int main() {
  LsSpoolRec s12 = spool(12, "KEY00012");
  s12.tag_count = 2;
  strcpy(s12.tags[0].uid, "04:A1:B2:C3:D4:E5:F6");
  s12.tags[0].format = LS_TAGFMT_NTAG;
  strcpy(s12.tags[1].uid, "A1B2C3D4E5F60718293A4B5C6D7E8F90");
  s12.tags[1].format = LS_TAGFMT_BAMBU;
  LsFilamentRec f3 = {};
  f3.id = 3; strcpy(f3.ss_key, "KEYF0003"); f3.vendor_id = 7;
  strcpy(f3.material, "PLA"); strcpy(f3.name, "Matte Black");
  f3.density = 1.24f; f3.diameter = 1.75f;
  LsVendorRec v7 = {};
  v7.id = 7; strcpy(v7.ss_key, "KEYV0007"); strcpy(v7.name, "Bambu Lab");
  v7.valid = LS_VENV_EMPTY_SPOOL_WEIGHT; v7.empty_spool_weight = 196.0f;

  // ---- Archive record embeds spool, filament and vendor ----
  assert(lsArchiveRecordEncode(s12, f3, v7, g_recbuf, sizeof(g_recbuf)) == LS_ARCHIVE_RECORD_BYTES);
  LsSpoolRec ds; LsFilamentRec df; LsVendorRec dv;
  assert(lsArchiveRecordDecode(g_recbuf, sizeof(g_recbuf), ds, df, dv) == LS_OK);
  assert(ds.id == 12 && strcmp(ds.ss_key, "KEY00012") == 0 && ds.rev_seq == 50);
  assert(ds.tag_count == 2 && strcmp(ds.tags[0].uid, "04:A1:B2:C3:D4:E5:F6") == 0);
  assert(df.id == 3 && strcmp(df.name, "Matte Black") == 0 && df.vendor_id == 7);
  assert(dv.id == 7 && strcmp(dv.name, "Bambu Lab") == 0 && dv.empty_spool_weight == 196.0f);
  // A flipped bit anywhere in the embedded records is refused.
  for (size_t bit = 0; bit < LS_ARCHIVE_RECORD_BYTES * 8; bit += 97) {
    uint8_t bad[LS_ARCHIVE_RECORD_BYTES];
    memcpy(bad, g_recbuf, sizeof(bad));
    bad[bit / 8] ^= (uint8_t)(1u << (bit % 8));
    assert(lsArchiveRecordDecode(bad, sizeof(bad), ds, df, dv) != LS_OK);
  }
  // The slim index entry can be read straight from the archived record.
  LsArchiveIndexEntry e;
  assert(lsArchiveRecordReadIndex(g_recbuf, sizeof(g_recbuf), e) == LS_OK);
  assert(e.spool_id == 12 && e.rev_seq == 50 && strncmp(e.ss_key, "KEY00012", LS_KEY_CHARS) == 0);
  assert(e.tag_count == 2 && e.tag_len[0] == 7 && e.tag_len[1] == 16);

  // ---- Active first, then the former tag of an archived spool, then unknown ----
  lsStoreInit(&g_store, "7K3M9QPX", 0);
  lsArchiveInit(&g_arch);
  assert(lsStoreAddSpool(&g_store, s12) == LS_OK);
  int slot = lsStoreFindSpoolByTag(&g_store, "04a1b2c3d4e5f6");
  assert(slot >= 0);
  // Archive it: index first, then free the active slot (the tag becomes free).
  assert(lsArchiveIndexAdd(&g_arch, s12) == LS_OK);
  assert(lsStoreUnslotSpool(&g_store, 12) == LS_OK);
  // Never read the archive file for a lookup: only the index answers.
  assert(lsStoreFindSpoolByTag(&g_store, "04:A1:B2:C3:D4:E5:F6") < 0);
  int ai = lsArchiveFindByTag(&g_arch, "04:A1:B2:C3:D4:E5:F6");
  assert(ai == 0);
  assert(g_arch.entries[ai].spool_id == 12);
  assert(lsArchiveFindByTag(&g_arch, "04A1B2C3D4E5F6") == 0);
  assert(lsArchiveFindByTag(&g_arch, "a1b2c3d4e5f60718293a4b5c6d7e8f90") == 0);
  assert(lsArchiveFindByTag(&g_arch, "DEADBEEF") < 0);
  assert(lsArchiveFindByNumber(&g_arch, 12) == 0);
  assert(lsArchiveFindByNumber(&g_arch, 13) < 0);
  // Tag freed: a new active spool can take it.
  LsSpoolRec s13 = spool(13, "KEY00013");
  s13.tag_count = 1;
  strcpy(s13.tags[0].uid, "04:A1:B2:C3:D4:E5:F6");
  s13.tags[0].format = LS_TAGFMT_NTAG;
  assert(lsStoreAddSpool(&g_store, s13) == LS_OK);
  int ns = lsStoreFindSpoolByTag(&g_store, "04A1B2C3D4E5F6");
  assert(ns >= 0);
  LsSpoolRec got;
  assert(lsStoreGetSpool(&g_store, ns, got) == LS_OK && got.id == 13);
  // Restore: remove from index, add back to the active slots.
  assert(lsArchiveIndexRemove(&g_arch, 12));
  assert(g_arch.count == 0 && lsArchiveFindByTag(&g_arch, "04:A1:B2:C3:D4:E5:F6") < 0);
  assert(lsStoreAddSpool(&g_store, s12) == LS_OK);

  // ---- Visible number: current number first, then former numbers ----
  {
    LsStore st;
    lsStoreInit(&st, "7K3M9QPX", 0);
    LsSpoolRec a = spool(5, "KEYA0005");
    LsSpoolRec b = spool(7, "KEYB0007");
    b.old_id_count = 2;
    b.old_ids[0] = 5;
    b.old_ids[1] = 12;
    assert(lsStoreAddSpool(&st, a) == LS_OK);
    assert(lsStoreAddSpool(&st, b) == LS_OK);
    int sa = lsStoreFindSpoolById(&st, 5);
    assert(sa >= 0);
    // Number 5 is the current number of A, so A wins even though B has it as
    // a former number.
    assert(lsStoreFindSpoolByNumber(&st, 5) == sa);
    int sb = lsStoreFindSpoolById(&st, 7);
    assert(lsStoreFindSpoolByNumber(&st, 7) == sb);
    // Only B carries 12 as a former number.
    assert(lsStoreFindSpoolByNumber(&st, 12) == sb);
    assert(lsStoreFindSpoolByNumber(&st, 99) < 0);
    // Delete A: number 5 is now found through B's former numbers.
    assert(lsStoreDeleteRecord(&st, LS_TYPE_SPOOL, 5, 1) == LS_OK);
    assert(lsStoreFindSpoolByNumber(&st, 5) == sb);
  }

  // ---- Archive full on the 2001st entry: LS-18 ----
  {
    lsArchiveInit(&g_arch);
    for (uint32_t i = 1; i <= 2000; i++) {
      LsSpoolRec s = spool(i, "KEY00000");
      lsKeyMake(9000 + i, s.ss_key);
      assert(lsArchiveIndexAdd(&g_arch, s) == LS_OK);
    }
    LsSpoolRec s = spool(2001, "KEY00000");
    lsKeyMake(99999, s.ss_key);
    assert(lsArchiveIndexAdd(&g_arch, s) == LS_ERR_ARCHIVE_FULL);
    assert(g_arch.count == 2000);
  }
  return 0;
}
'''

with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "t.cpp"
    binary = Path(tmp) / "t"
    cpp.write_text(source)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "src"),
                    str(cpp),
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/local_store_entries.cpp"),
                    str(root / "src/services/local_store.cpp"),
                    str(root / "src/services/local_store_state.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local store archive: ok")
