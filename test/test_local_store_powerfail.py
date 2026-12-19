"""Compile the local storage layer and cut the power before EVERY single
mutating step (flash erase, flash write, card write) for the four paths of
N-03 / C-32: journal append (puffer), state A/B write including the head
piece (stand, kopf), history append and rollover (verlauf), and importing a
backup as a new stand (einspielen). Both a clean cut and a half-done write
are tried at every step; after each cut a fresh boot must load a readable
inventory and lose at most the change that was being written."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "local_store_ram.h"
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
static LsStore g_st2;
static LsArchiveIndex g_ar2;
static LsStorage g_dev2;
static LsStore g_imp;
static LsStore g_bk_store;
static LsStore g_bk_imp;
static LsStorage g_bk_dev;
static uint8_t g_bk_flash[LS_FLASH_BUFFER_BYTES];
static uint8_t g_bk_state[2][LS_STATE_FILE_BYTES];
static uint8_t g_bk_info[LS_INFO_FILE_BYTES];
static uint8_t g_bk_hist[2][4096];
static uint8_t g_bk_present[24];
static char g_id[LS_INV_ID_CHARS + 1];

static bool busy(const LsStorage* d) {
  const bool dirty = d->store && d->store->seq > d->last_stand_seq;
  return d->loading || d->wr_phase != LS_WR_IDLE || d->force_write || dirty;
}

static void pump(LsStorage* d, uint32_t* t, bool calm) {
  for (int i = 0; i < 4000; i++) {
    if (!busy(d)) break;
    *t += 5;
    lsStorageStep(d, calm, *t);
  }
}

static bool bootFresh(const char* expected, uint32_t* t) {
  LsBootCfg cfg = { expected, *t };
  const LsStatus s = lsStorageBoot(&g_io, &g_st2, &g_ar2, cfg, &g_dev2);
  if (s != LS_OK) return false;
  pump(&g_dev2, t, true);
  return g_dev2.boot_status == LS_OK && !g_dev2.loading;
}

static size_t buildEntry(uint8_t* out, size_t cap, uint8_t type, uint32_t seq,
                         const char* inv, const uint8_t* payload, uint16_t plen) {
  LsEntryView v = {};
  v.type = type;
  v.seq = seq;
  snprintf(v.inventory_id, sizeof(v.inventory_id), "%s", inv);
  v.payload = payload;
  v.payload_len = plen;
  return lsEntryEncode(v, out, cap);
}

static LsSpoolRec makeSpool(uint32_t id, const char* key, float weight) {
  LsSpoolRec s = {};
  s.id = id;
  strcpy(s.ss_key, key);
  s.rev_seq = 1;
  s.updated_at = 100;
  s.valid = LS_SPV_FILAMENT | LS_SPV_USED | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
  s.filament_id = 3;
  s.used_weight = weight;
  s.initial_weight = 1000.0f;
  s.spool_weight = 196.0f;
  strcpy(s.location, "Shelf A");
  return s;
}

static void snapshot() {
  memcpy(g_bk_flash, g_sim.flash, sizeof(g_bk_flash));
  memcpy(g_bk_state, g_sim.state, sizeof(g_bk_state));
  memcpy(g_bk_info, g_sim.info, sizeof(g_bk_info));
  memcpy(g_bk_hist[0], g_sim.history[0], 4096);
  memcpy(g_bk_hist[1], g_sim.history[1], 4096);
  memcpy(g_bk_present, g_sim.files_present, sizeof(g_bk_present));
  g_bk_store = g_st;
  g_bk_dev = g_dev;
  g_bk_imp = g_imp;
}

static void restore() {
  memcpy(g_sim.flash, g_bk_flash, sizeof(g_bk_flash));
  memcpy(g_sim.state, g_bk_state, sizeof(g_bk_state));
  memcpy(g_sim.info, g_bk_info, sizeof(g_bk_info));
  memcpy(g_sim.history[0], g_bk_hist[0], 4096);
  memcpy(g_sim.history[1], g_bk_hist[1], 4096);
  memcpy(g_sim.files_present, g_bk_present, sizeof(g_bk_present));
  g_st = g_bk_store;
  g_imp = g_bk_imp;
  g_dev = g_bk_dev;
  g_dev.io = &g_io;
  g_dev.store = &g_st;
  g_dev.archive = &g_arch;
  simDisarm(&g_sim);
  g_sim.op_count = 0;
}

static void freshSetup(uint32_t* t) {
  memset(&g_sim, 0, sizeof(g_sim));
  memset(&g_dev, 0, sizeof(g_dev));
  g_sim.card_present = 1;
  simArmCut(&g_sim, -1, false);
  simBind(&g_io, &g_sim);
  assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0xCAFEBABE11ULL, &g_dev) == LS_OK);
  pump(&g_dev, t, true);
  assert(g_dev.wr_phase == LS_WR_IDLE && g_dev.slot_valid[0] == 1);
  simDisarm(&g_sim);
  g_sim.op_count = 0;
  snprintf(g_id, sizeof(g_id), "%s", g_st.inventory_id);
}

static void tryHist(LsStorage* d, const LsHistoryEvent& e) {
  if (g_sim.dead) return;
  const bool ok = lsStorageHistoryAppend(d, e);
  if (!g_sim.dead) assert(ok);
}

static void tryRoll(LsStorage* d) {
  if (g_sim.dead) return;
  const bool ok = lsStorageHistoryRollover(d);
  if (!g_sim.dead) assert(ok);
}

// ------------------------------------------------------------
//  1. Journal append (puffer) with a sector crossing
// ------------------------------------------------------------
static void scenarioJournal(uint32_t* t) {
  for (int partial = 0; partial < 2; partial++) {
    for (int k = 0; k < 12; k++) {
      freshSetup(t);
      *t += 100;
      uint8_t rec[LS_SPOOL_RECORD_BYTES];
      uint8_t ent[LS_ENTRY_OVERHEAD + LS_SPOOL_RECORD_BYTES];
      const uint32_t n_entries = 10;
      // Ops: 0 erase, 1 header (next sector prepared once), 2..8 entries
      // 0..6, 9..11 entries 7..9 into the prepared next sector.
      simArmCut(&g_sim, k, partial != 0);
      if (!g_sim.dead) (void)lsStorageJournalPrepare(&g_dev);  // ops 0,1
      for (uint32_t i = 0; i < 7 && !g_sim.dead; i++) {
        char key[9];
        lsKeyMake(100 + i, key);
        LsSpoolRec sp = makeSpool(100 + i, key, 900.0f + (float)i);
        assert(lsSpoolEncode(sp, rec, sizeof(rec)) == LS_OK);
        const size_t en = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, i + 1u, g_id, rec, sizeof(rec));
        assert(en == sizeof(ent));
        const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en);
        if (!g_sim.dead) assert(jst == LS_OK);
      }
      if (!g_sim.dead) (void)lsStorageJournalPrepare(&g_dev);  // ops 9,10
      for (uint32_t i = 7; i < n_entries && !g_sim.dead; i++) {
        char key[9];
        lsKeyMake(100 + i, key);
        LsSpoolRec sp = makeSpool(100 + i, key, 900.0f + (float)i);
        assert(lsSpoolEncode(sp, rec, sizeof(rec)) == LS_OK);
        const size_t en = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, i + 1u, g_id, rec, sizeof(rec));
        const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en);
        if (!g_sim.dead) assert(jst == LS_OK);
      }
      simDisarm(&g_sim);
      assert(bootFresh(g_id, t));
      uint32_t completed = 0;
      for (uint32_t i = 0; i < n_entries; i++) {
        const int op = i < 7 ? (int)(2 + i) : (int)(9 + (i - 7));
        const bool did = op < k;
        if (did) completed++;
        const int slot = lsStoreFindSpoolById(&g_st2, (uint32_t)(100 + i));
        assert((slot >= 0) == did);
        if (did) {
          LsSpoolRec got;
          assert(lsStoreGetSpool(&g_st2, slot, got) == LS_OK);
          assert(got.used_weight == 900.0f + (float)i);
        }
      }
      assert(g_st2.seq == completed);
    }
  }
}

// ------------------------------------------------------------
//  2. State write (stand) including the head piece (kopf)
// ------------------------------------------------------------
static void buildStateBaseline(uint32_t* t) {
  freshSetup(t);
  assert(lsStorageJournalPrepare(&g_dev));
  uint8_t rec[LS_SPOOL_RECORD_BYTES];
  uint8_t ent[LS_ENTRY_OVERHEAD + LS_SPOOL_RECORD_BYTES];
  uint8_t pay[80];
  LsSpoolRec sp1 = makeSpool(1, "KEY00001", 1000.0f);
  sp1.rev_seq = 1; sp1.updated_at = 100;
  assert(lsSpoolEncode(sp1, rec, sizeof(rec)) == LS_OK);
  size_t en = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, 1, g_id, rec, sizeof(rec));
  { const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en); if (!g_sim.dead) assert(jst == LS_OK); }
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
  LsSpoolRec before, after;
  assert(lsStoreFindSpoolRec(&g_st, 1, before) == LS_OK);
  after = before; after.used_weight = 812.0f; after.updated_at = 200;
  size_t plen = 0;
  assert(lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen));
  en = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, 2, g_id, pay, (uint16_t)plen);
  { const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en); if (!g_sim.dead) assert(jst == LS_OK); }
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
  before = after; after.used_weight = 700.0f; after.updated_at = 300;
  assert(lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen));
  en = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, 3, g_id, pay, (uint16_t)plen);
  { const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en); if (!g_sim.dead) assert(jst == LS_OK); }
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
}

static void scenarioState(uint32_t* t) {
  buildStateBaseline(t);
  snapshot();
  // Dry run: how many mutating steps does a complete state write take?
  restore();
  uint32_t now = 50000;
  for (int i = 0; i < 500 && busy(&g_dev); i++) { now += 5; lsStorageStep(&g_dev, true, now); }
  assert(!busy(&g_dev) && g_dev.wr_phase == LS_WR_IDLE);
  assert(g_dev.last_stand_seq == 3);
  const int total = g_sim.op_count;
  assert(total >= (int)LS_STATE_PIECES);
  for (int partial = 0; partial < 2; partial++) {
    for (int k = 0; k < total; k++) {
      restore();
      uint32_t tt = 50000;
      simArmCut(&g_sim, k, partial != 0);
      for (int i = 0; i < 500 && !g_sim.dead && busy(&g_dev); i++) {
        tt += 5;
        lsStorageStep(&g_dev, true, tt);
      }
      simDisarm(&g_sim);
      assert(bootFresh(g_id, &tt));  // never LS-06, never a torn record
      LsSpoolRec got;
      assert(lsStoreFindSpoolRec(&g_st2, 1, got) == LS_OK);
      assert(got.used_weight == 700.0f && got.rev_seq == 3);
      assert(g_st2.seq == 3);
      // A stand that claims to be the new one must carry the full CRC seq.
      for (int s = 0; s < 2; s++) {
        if (g_dev2.slot_valid[s]) assert(g_dev2.slot_seq[s] <= 3);
      }
    }
  }
}

// ------------------------------------------------------------
//  3. History append and rollover (verlauf)
// ------------------------------------------------------------
static void scenarioHistory(uint32_t* t) {
  freshSetup(t);
  snapshot();
  for (int partial = 0; partial < 2; partial++) {
    for (int k = 0; k < 5; k++) {
      restore();
      uint32_t tt = 1000;
      simArmCut(&g_sim, k, partial != 0);
      LsHistoryEvent e = {};
      strcpy(e.ss_key, "KEY00001");
      e.source = LS_SOURCE_TAG;
      e.kind = LS_HIST_WEIGH;
      e.seq = 1; e.time = 100; e.before = 900; e.after = 800;
      tryHist(&g_dev, e);
      e.seq = 2; e.time = 200; e.before = 800; e.after = 700;
      tryHist(&g_dev, e);
      tryRoll(&g_dev);
      e.seq = 3; e.time = 300; e.before = 700; e.after = 600;
      tryHist(&g_dev, e);
      e.seq = 4; e.time = 400; e.before = 600; e.after = 500;
      tryHist(&g_dev, e);
      simDisarm(&g_sim);
      assert(bootFresh(g_id, &tt));
      const uint32_t f1 = (uint32_t)((k >= 1) + (k >= 2));
      const bool h2 = (k >= 3) || (k == 2 && partial != 0);
      if (h2) {
        assert(g_dev2.hist_file == 2);
        assert(g_dev2.hist_used == 32u * (uint32_t)((k >= 4) + (k >= 5)));
      } else {
        assert(g_dev2.hist_file == 1);
        assert(g_dev2.hist_used == 32u * f1);
      }
      // Every event the boot reports decodes and is complete.
      char pth[64];
      lsPathHistoryFile(g_dev2.hist_file, pth, sizeof(pth));
      uint8_t raw[32];
      for (uint32_t i = 0; i < g_dev2.hist_used / 32u; i++) {
        assert(simFileRead(&g_sim, pth, i * 32u, raw, 32));
        LsHistoryEvent rd;
        assert(lsHistoryDecode(raw, 32, rd) == LS_OK);
        if (g_dev2.hist_file == 2) assert(rd.seq == 3u + i);
        else assert(rd.seq == 1u + i);
      }
    }
  }
}

// ------------------------------------------------------------
//  4. Import as a new stand (einspielen)
// ------------------------------------------------------------
static void buildImportBaseline(uint32_t* t) {
  freshSetup(t);
  assert(lsStorageJournalPrepare(&g_dev));
  uint8_t rec[LS_SPOOL_RECORD_BYTES];
  uint8_t ent[LS_ENTRY_OVERHEAD + LS_SPOOL_RECORD_BYTES];
  uint8_t pay[80];
  LsSpoolRec sp1 = makeSpool(1, "KEY00001", 1000.0f);
  assert(lsSpoolEncode(sp1, rec, sizeof(rec)) == LS_OK);
  size_t en = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, 1, g_id, rec, sizeof(rec));
  { const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en); if (!g_sim.dead) assert(jst == LS_OK); }
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
  LsSpoolRec before, after;
  assert(lsStoreFindSpoolRec(&g_st, 1, before) == LS_OK);
  after = before; after.used_weight = 812.0f; after.updated_at = 200;
  size_t plen = 0;
  assert(lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen));
  en = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, 2, g_id, pay, (uint16_t)plen);
  { const LsStatus jst = lsStorageJournalAppend(&g_dev, ent, en); if (!g_sim.dead) assert(jst == LS_OK); }
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
  pump(&g_dev, t, true);  // persist the old stand (seq 2)
  assert(g_dev.wr_phase == LS_WR_IDLE && g_dev.last_stand_seq == 2);
  simDisarm(&g_sim);
  g_sim.op_count = 0;
  // The new imported store: only spool 5, seq not yet above the highest.
  lsStoreInit(&g_imp, g_id, 2);
  LsSpoolRec s5 = makeSpool(5, "KEY00005", 1000.0f);
  s5.rev_seq = 1; s5.updated_at = 100;
  assert(lsStoreAddSpool(&g_imp, s5) == LS_OK);
}

static void scenarioImport(uint32_t* t) {
  buildImportBaseline(t);
  snapshot();
  restore();
  simDisarm(&g_sim);
  g_sim.op_count = 0;
  assert(lsStorageImportBegin(&g_dev, &g_imp));
  uint32_t now = 60000;
  while (g_dev.wr_phase != LS_WR_IDLE && !g_sim.dead) { now += 5; lsStorageStep(&g_dev, true, now); }
  assert(g_dev.wr_phase == LS_WR_IDLE && g_dev.store == &g_imp);
  const uint32_t iseq = g_imp.seq;
  assert(iseq == 3);
  const int total = g_sim.op_count;
  assert(total >= (int)LS_STATE_PIECES);
  for (int partial = 0; partial < 2; partial++) {
    for (int k = 0; k < total; k++) {
      restore();
      uint32_t tt = 60000;
      simArmCut(&g_sim, k, partial != 0);
      assert(lsStorageImportBegin(&g_dev, &g_imp));
      for (int i = 0; i < 500 && !g_sim.dead && g_dev.wr_phase != LS_WR_IDLE; i++) {
        tt += 5;
        lsStorageStep(&g_dev, true, tt);
      }
      simDisarm(&g_sim);
      assert(bootFresh(g_id, &tt));
      if (lsStoreFindSpoolById(&g_st2, 5) >= 0) {
        // The new stand made it (complete pieces + verified head)
        assert(g_st2.seq == iseq && g_st2.marks_complete_from == iseq);
        assert(lsStoreFindSpoolById(&g_st2, 1) < 0);
        LsSpoolRec got;
        assert(lsStoreFindSpoolRec(&g_st2, 5, got) == LS_OK);
        assert(got.used_weight == 1000.0f);
      } else {
        // The old stand is still intact, nothing torn
        LsSpoolRec got;
        assert(lsStoreFindSpoolRec(&g_st2, 1, got) == LS_OK);
        assert(got.used_weight == 812.0f && g_st2.seq >= 2);
      }
    }
  }
}

int main() {
  uint32_t t = 1000;
  scenarioJournal(&t);
  scenarioState(&t);
  scenarioHistory(&t);
  scenarioImport(&t);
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
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/local_store_entries.cpp"),
                    str(root / "src/services/local_store.cpp"),
                    str(root / "src/services/local_store_state.cpp"),
                    str(root / "src/services/local_storage.cpp"),
                    str(root / "src/services/local_storage_archive.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local store powerfail: ok")
