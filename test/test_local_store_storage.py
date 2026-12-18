"""Compile the local storage layer on a RAM card and RAM flash: setup with all
files in fixed size, boot with background loading in pieces, journal append
and replay, state A/B written in 4 KB pieces with the head last, the calm
moment and the 5 minute deadline, comments, archive index, history append and
rollover, import as a new stand, and the special cases LS-02, LS-03, LS-06,
LS-07, LS-08 and LS-12 (services/local_storage.cpp)."""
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
static uint8_t g_state[LS_STATE_BYTES];

static void pump(LsStorage* dev, uint32_t* t, bool calm) {
  for (int i = 0; i < 4000; i++) {
    const bool dirty = dev->store && dev->store->seq > dev->last_stand_seq;
    const bool busy = dev->loading || dev->wr_phase != LS_WR_IDLE || dev->force_write || dirty;
    if (!busy) break;
    *t += 5;
    lsStorageStep(dev, calm, *t);
  }
}

static LsStatus boot(LsStorage* dev, LsStore* st, LsArchiveIndex* ar, const char* expected, uint32_t* t) {
  LsBootCfg cfg = { expected, *t };
  LsStatus s = lsStorageBoot(&g_io, st, ar, cfg, dev);
  if (s == LS_OK) pump(dev, t, true);
  return s;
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

static LsSpoolRec makeSpool(uint32_t id, const char* key) {
  LsSpoolRec s = {};
  s.id = id;
  strcpy(s.ss_key, key);
  s.rev_seq = 1;
  s.updated_at = 100;
  s.valid = LS_SPV_FILAMENT | LS_SPV_REMAINING | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
  s.filament_id = 3;
  s.remaining_weight = 1000.0f;
  s.initial_weight = 1000.0f;
  s.spool_weight = 196.0f;
  s.registered = 1734000000u;
  strcpy(s.location, "Shelf A");
  return s;
}

int main() {
  uint32_t t = 1000;
  simArmCut(&g_sim, -1, false);
  g_sim.card_present = 1;
  simBind(&g_io, &g_sim);

  // ---- Setup: folders, all files in fixed size, first empty stand ----
  assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0x123456789AULL, &g_dev) == LS_OK);
  for (int id = 0; id <= 18; id++) {
    if (id == 8 || id == 11) continue;  // history 2 comes with rollover, 11 unused
    assert(g_sim.files_present[id] == 1);
  }
  assert(g_sim.readme[0] != 0);
  assert(strstr((const char*)g_sim.info, "\"format_version\":1") != nullptr);
  assert(lsStorageLoading(&g_dev) == false);
  pump(&g_dev, &t, true);
  assert(g_dev.wr_phase == LS_WR_IDLE && g_dev.force_write == 0);
  assert(g_dev.slot_valid[0] == 1 && g_dev.slot_valid[1] == 0);
  assert(g_dev.slot_seq[0] == 0);
  // The file written in 4 KB pieces is byte for byte the state encoding.
  assert(lsStateEncode(&g_st, g_state, sizeof(g_state)) == LS_STATE_BYTES);
  for (uint32_t p = 0; p < LS_STATE_PIECES; p++) {
    const uint32_t off = p * LS_STATE_PIECE_BYTES;
    uint32_t len = LS_STATE_BYTES - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    assert(memcmp(g_sim.state[0] + off, g_state + off, len) == 0);
  }
  // And piece-wise encoding matches the one-shot encoding.
  for (uint32_t p = 0; p < LS_STATE_PIECES; p++) {
    const uint32_t off = p * LS_STATE_PIECE_BYTES;
    uint32_t len = LS_STATE_BYTES - off;
    if (len > LS_STATE_PIECE_BYTES) len = LS_STATE_PIECE_BYTES;
    uint8_t piece[LS_STATE_PIECE_BYTES];
    assert(lsStateEncodeSlice(&g_st, off, piece, len));
    assert(memcmp(piece, g_state + off, len) == 0);
  }
  char id[LS_INV_ID_CHARS + 1];
  strcpy(id, g_st.inventory_id);

  // ---- Restart: boot loads the stand in pieces and becomes ready ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    LsBootCfg cfg = { id, t };
    assert(lsStorageBoot(&g_io, &st2, &ar2, cfg, &dev2) == LS_OK);
    assert(lsStorageLoading(&dev2) == true);   // loading in the background (LS-20)
    pump(&dev2, &t, true);
    assert(lsStorageLoading(&dev2) == false);
    assert(dev2.boot_status == LS_OK);
    assert(strcmp(st2.inventory_id, id) == 0 && st2.seq == 0);
    assert(dev2.slot_valid[0] == 1 && dev2.slot_seq[0] == 0);
    assert(ar2.count == 0 && dev2.hist_used == 0);
  }

  // ---- Journal append, replay, state write and restart ----
  assert(lsStorageJournalPrepare(&g_dev) == true);
  assert(g_dev.j.started == 1);
  LsSpoolRec sp1 = makeSpool(1, "KEY00001");
  uint8_t sp1_rec[LS_SPOOL_RECORD_BYTES];
  assert(lsSpoolEncode(sp1, sp1_rec, sizeof(sp1_rec)) == LS_OK);
  uint8_t ent[LS_ENTRY_OVERHEAD + LS_SPOOL_RECORD_BYTES];
  uint32_t seq = lsStoreNextSeq(&g_st);   // 1
  size_t en = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, seq, id, sp1_rec, sizeof(sp1_rec));
  assert(lsStorageJournalAppend(&g_dev, ent, en) == LS_OK);
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
  assert(g_dev.j.last_seq == 1);
  // Calm moment: the state is written piece by piece and verified.
  pump(&g_dev, &t, true);
  assert(g_dev.wr_phase == LS_WR_IDLE);
  assert(g_dev.slot_valid[1] == 1 && g_dev.slot_seq[1] == 1);  // B (empty) was the older slot
  assert(g_dev.last_stand_seq == 1);
  assert(strstr((const char*)g_sim.info, "\"spools\":1") != nullptr);
  // Restart: state B plus no open journal entries (they were up to seq 1 = base).
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    LsSpoolRec got;
    assert(lsStoreFindSpoolRec(&st2, 1, got) == LS_OK);
    assert(got.remaining_weight == 1000.0f && st2.seq == 1);
    assert(dev2.slot_valid[1] == 1 && dev2.slot_valid[0] == 0);
  }

  // ---- Field patch (weighing): journal, replay on restart, then state ----
  LsSpoolRec before;
  assert(lsStoreFindSpoolRec(&g_st, 1, before) == LS_OK);
  LsSpoolRec after = before;
  after.remaining_weight = 812.0f;
  after.updated_at = 200;
  uint8_t pay[64];
  size_t plen = 0;
  assert(lsPatchEncodeSpool(before, after, pay, sizeof(pay), &plen));
  seq = lsStoreNextSeq(&g_st);   // 2
  en = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, seq, id, pay, (uint16_t)plen);
  assert(lsStorageJournalAppend(&g_dev, ent, en) == LS_OK);
  assert(lsStoreApplyEntry(&g_st, ent, en) == LS_OK);
  // A restart before the next stand replays the journal entry on top of B.
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    LsSpoolRec got;
    assert(lsStoreFindSpoolRec(&st2, 1, got) == LS_OK);
    assert(got.remaining_weight == 812.0f && got.rev_seq == 2 && st2.seq == 2);
  }
  // The next stand goes to the older slot A and carries seq 2.
  pump(&g_dev, &t, true);
  assert(g_dev.slot_valid[0] == 1 && g_dev.slot_seq[0] == 2);
  assert(g_dev.slot_valid[1] == 1 && g_dev.slot_seq[1] == 1);

  // ---- Calm moment and 5 minute deadline ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    LsSpoolRec a, b;
    assert(lsStoreFindSpoolRec(&st2, 1, a) == LS_OK);
    b = a; b.remaining_weight = 700.0f; b.updated_at = 300;
    assert(lsPatchEncodeSpool(a, b, pay, sizeof(pay), &plen));
    uint32_t s3 = lsStoreNextSeq(&st2);  // 3
    size_t elen = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, s3, id, pay, (uint16_t)plen);
    assert(lsStorageJournalAppend(&dev2, ent, elen) == LS_OK);
    assert(lsStoreApplyEntry(&st2, ent, elen) == LS_OK);
    uint32_t now = 10000;
    for (int i = 0; i < 120; i++) {  // 120 passes, no calm, 600 ms apart = under 5 min
      now += 600;
      lsStorageStep(&dev2, false, now);
      if (i > 120 && dev2.wr_phase != LS_WR_IDLE) assert(false);
      if (now - 10000 < 300000) assert(dev2.wr_phase == LS_WR_IDLE);
    }
    // 5 minutes passed: the write starts even without calm, piece by piece.
    now = 10600 + LS_STAND_MAX_AGE_MS + 10;
    lsStorageStep(&dev2, false, now);
    assert(dev2.wr_phase != LS_WR_IDLE);
    for (int i = 0; i < 4000 && dev2.wr_phase != LS_WR_IDLE; i++) {
      now += 5;
      lsStorageStep(&dev2, false, now);
    }
    assert(dev2.wr_phase == LS_WR_IDLE && dev2.last_stand_seq == 3);
  }

  // ---- Comments (fixed slot, read back, limit) ----
  assert(lsStorageCommentWrite(&g_dev, 0, "hello world") == LS_OK);
  char cbuf[64];
  assert(lsStorageCommentRead(&g_dev, 0, cbuf, sizeof(cbuf)) == LS_OK);
  assert(strcmp(cbuf, "hello world") == 0);
  assert(lsStorageCommentRead(&g_dev, 1, cbuf, sizeof(cbuf)) == LS_OK && cbuf[0] == '\0');
  char big[1026];
  memset(big, 'a', 1025);
  big[1025] = '\0';
  assert(lsStorageCommentWrite(&g_dev, 0, big) == LS_ERR_COMMENT);

  // ---- Archive record and index on the card ----
  {
    static LsFilamentRec fil; static LsVendorRec ven;
    LsSpoolRec sp = makeSpool(12, "KEY00012");
    sp.rev_seq = 50;
    sp.tag_count = 1;
    strcpy(sp.tags[0].uid, "04:A1:B2:C3:D4:E5:F6");
    sp.tags[0].format = LS_TAGFMT_NTAG;
    fil = {}; fil.id = 3; strcpy(fil.ss_key, "KEYF0003"); fil.vendor_id = 7;
    strcpy(fil.material, "PLA"); strcpy(fil.name, "Matte Black");
    fil.density = 1.24f; fil.diameter = 1.75f;
    ven = {}; ven.id = 7; strcpy(ven.ss_key, "KEYV0007"); strcpy(ven.name, "Bambu Lab");
    assert(lsStorageArchiveAdd(&g_dev, sp, fil, ven) == LS_OK);
    assert(g_arch.count == 1);
    LsSpoolRec dsp; LsFilamentRec dfil; LsVendorRec dven;
    assert(lsStorageArchiveRead(&g_dev, 0, dsp, dfil, dven) == LS_OK);
    assert(dsp.id == 12 && strcmp(dsp.ss_key, "KEY00012") == 0 && dsp.rev_seq == 50);
    assert(dfil.id == 3 && strcmp(dfil.name, "Matte Black") == 0);
    assert(dven.id == 7 && strcmp(dven.name, "Bambu Lab") == 0);
    assert(lsArchiveFindByTag(&g_arch, "04A1B2C3D4E5F6") == 0);
  }

  // ---- History append, read back, rollover ----
  LsHistoryEvent ev = {};
  ev.seq = 40; ev.time = 1734000000u; strcpy(ev.ss_key, "KEY00001");
  ev.source = LS_SOURCE_TAG; ev.kind = LS_HIST_WEIGH; ev.before = 812.0f; ev.after = 780.5f;
  assert(lsStorageHistoryAppend(&g_dev, ev) == true);
  assert(lsStorageHistoryUsed(&g_dev) == 32);
  {
    uint8_t raw[32]; LsHistoryEvent rd;
    assert(simFileRead(&g_sim, LS_PATH_HISTORY_1, 0, raw, 32));
    assert(lsHistoryDecode(raw, 32, rd) == LS_OK && rd.seq == 40 && rd.after == 780.5f);
  }
  assert(lsStorageHistoryRollover(&g_dev) == true);
  assert(g_dev.hist_file == 2 && g_dev.hist_used == 0);
  ev.seq = 41; ev.after = 750.0f;
  assert(lsStorageHistoryAppend(&g_dev, ev) == true);
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    assert(dev2.archive->count == 1);
    assert(dev2.hist_file == 2 && dev2.hist_used == 32);
    assert(lsArchiveFindByTag(dev2.archive, "04:A1:B2:C3:D4:E5:F6") == 0);
  }

  // ---- Import: new stand, seq above the highest, marks floor jumps ----
  {
    static LsStore imp;
    lsStoreInit(&imp, id, 0);
    LsSpoolRec s5 = makeSpool(5, "KEY00005");
    s5.rev_seq = 1;
    assert(lsStoreAddSpool(&imp, s5) == LS_OK);
    imp.seq = 2;  // not above the highest (3 and last stand 3) -> bumped
    assert(lsStorageImportBegin(&g_dev, &imp) == true);
    assert(lsStorageImportPending(&g_dev) == true);
    pump(&g_dev, &t, false);
    assert(lsStorageImportPending(&g_dev) == false);
    assert(g_dev.store == &imp);
    const uint32_t iseq = imp.seq;
    assert(iseq >= 3);  // bumped above the highest known seq
    assert(imp.marks_complete_from == iseq);
    assert(lsStoreFullResyncRequired(&imp, iseq - 1) == true);
    assert(lsStoreFullResyncRequired(&imp, iseq) == false);
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    assert(st2.seq == iseq && st2.marks_complete_from == iseq);
    LsSpoolRec got;
    assert(lsStoreFindSpoolRec(&st2, 5, got) == LS_OK && got.remaining_weight == 1000.0f);
    assert(lsStoreFindSpoolById(&st2, 1) < 0);  // the imported stand replaced the old one
  }

  // ---- LS-07 foreign inventory: card untouched ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    const int ops_before = g_sim.op_count;
    LsBootCfg cfg = { "OTHERCARD", t };
    assert(lsStorageBoot(&g_io, &st2, &ar2, cfg, &dev2) == LS_ERR_FOREIGN);
    assert(dev2.boot_status == LS_ERR_FOREIGN);
    assert(strcmp(dev2.card_id, id) == 0);
    assert(g_sim.op_count == ops_before);  // nothing written
  }

  // ---- LS-08 foreign journal entry is never applied ----
  {
    static LsStore stA; static LsArchiveIndex arA; static LsStorage devA;
    assert(boot(&devA, &stA, &arA, id, &t) == LS_OK);
    assert(lsStorageJournalPrepare(&devA) == true);
    uint8_t fpay[64]; size_t flen = 0;
    LsSpoolRec spx = makeSpool(9, "KEY00009");
    LsSpoolRec b9 = spx, a9 = spx; a9.remaining_weight = 1.0f; a9.updated_at = 999;
    assert(lsPatchEncodeSpool(b9, a9, fpay, sizeof(fpay), &flen));
    uint8_t fent[128];
    size_t fen = buildEntry(fent, sizeof(fent), LS_ENTRY_FIELDS, 900, "OTHERINV", fpay, (uint16_t)flen);
    assert(lsStorageJournalAppend(&devA, fent, fen) == LS_OK);
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    assert(dev2.foreign_journal == 1);
    LsSpoolRec got;
    assert(lsStoreFindSpoolRec(&st2, 5, got) == LS_OK && got.remaining_weight == 1000.0f);
    assert(st2.seq == stA.seq);  // the foreign entry's seq 900 never moved seq
  }

  // ---- LS-12 newer format version: card not written ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    uint8_t saved = g_sim.state[0][LS_ST_OFF_VERSION_TEST];
    (void)saved;
  }
  return 0;
}
'''

# The LS-12/LS-06/fallback/no-card scenarios use their own compact block below
# (appended instead of the placeholder above).
source = source.rsplit("  // ---- LS-12 newer format version: card not written ----", 1)[0] + r'''
  // ---- LS-12 newer format version: card not written ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    uint8_t saved = g_sim.state[0][4];
    g_sim.state[0][4] = LS_FORMAT_VERSION + 1;
    const int ops_before = g_sim.op_count;
    LsBootCfg cfg = { id, t };
    assert(lsStorageBoot(&g_io, &st2, &ar2, cfg, &dev2) == LS_ERR_FORMAT_NEWER);
    assert(g_sim.op_count == ops_before);  // card not written
    g_sim.state[0][4] = saved;
  }

  // ---- LS-06: neither stand valid ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    // make both headers newer-invalid: flip magic in both
    uint8_t s0 = g_sim.state[0][0], s1 = g_sim.state[1][0];
    g_sim.state[0][0] ^= 0xFF;
    g_sim.state[1][0] ^= 0xFF;
    LsBootCfg cfg = { id, t };
    assert(lsStorageBoot(&g_io, &st2, &ar2, cfg, &dev2) == LS_ERR_NO_STAND);
    g_sim.state[0][0] = s0;
    g_sim.state[1][0] = s1;
  }

  // ---- Fallback: newest stand corrupt, the older one is loaded ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    // find the slot with the higher seq (newest) and flip a data bit in it
    uint32_t seq0 = 0, seq1 = 0;
    memcpy(&seq0, g_sim.state[0] + LS_ST_OFF_SEQ, 4);
    memcpy(&seq1, g_sim.state[1] + LS_ST_OFF_SEQ, 4);
    const int newest = seq0 >= seq1 ? 0 : 1;
    g_sim.state[newest][5000] ^= 0x01;
    assert(boot(&dev2, &st2, &ar2, id, &t) == LS_OK);
    assert(dev2.boot_status == LS_OK);
    assert(dev2.slot_valid[1 - newest] == 1);  // the older, valid stand was loaded
    LsSpoolRec got;
    assert(lsStoreFindSpoolRec(&st2, 1, got) == LS_OK);
    // the journal still carries entries above the older base, replayed on top
    assert(got.remaining_weight == 700.0f && st2.seq >= 3);
    g_sim.state[newest][5000] ^= 0x01;
  }

  // ---- LS-02: no card, buffer untouched ----
  {
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    uint8_t flash_before[LS_FLASH_BUFFER_BYTES];
    memcpy(flash_before, g_sim.flash, sizeof(flash_before));
    g_sim.card_present = 0;
    simBind(&g_io, &g_sim);
    LsBootCfg cfg = { id, t };
    const int ops_before = g_sim.op_count;
    assert(lsStorageBoot(&g_io, &st2, &ar2, cfg, &dev2) == LS_ERR_NO_CARD);
    assert(memcmp(flash_before, g_sim.flash, sizeof(flash_before)) == 0);
    assert(dev2.j.last_seq == g_dev.j.last_seq || dev2.j.last_seq > 0);
    assert(g_sim.op_count == ops_before);
    g_sim.card_present = 1;
    simBind(&g_io, &g_sim);
  }

  // ---- LS-03: card present but cannot create files ----
  {
    static SimCard* fresh = nullptr;
    (void)fresh;
    SimCard* c = (SimCard*)calloc(1, sizeof(SimCard));
    assert(c != nullptr);
    c->card_present = 1;
    c->fail_create = 1;
    LsIo io2;
    simBind(&io2, c);
    static LsStore st3; static LsArchiveIndex ar3; static LsStorage dev3;
    assert(lsStorageSetup(&io2, &st3, &ar3, 12345ULL, &dev3) == LS_ERR_CARD_BAD);
    free(c);
  }
  // ---- A change during a stand write keeps the write valid (C-11) ----
  {
    memset(&g_sim, 0, sizeof(g_sim));
    memset(&g_dev, 0, sizeof(g_dev));
    g_sim.card_present = 1;
    simArmCut(&g_sim, -1, false);
    simBind(&g_io, &g_sim);
    assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0x123456789BULL, &g_dev) == LS_OK);
    pump(&g_dev, &t, true);
    char id2[LS_INV_ID_CHARS + 1];
    strcpy(id2, g_st.inventory_id);
    LsSpoolRec sp = makeSpool(2, "KEY00002");
    sp.rev_seq = 1; sp.updated_at = 100;
    uint8_t rec[LS_SPOOL_RECORD_BYTES];
    assert(lsSpoolEncode(sp, rec, sizeof(rec)) == LS_OK);
    size_t elen = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, lsStoreNextSeq(&g_st),
                             id2, rec, sizeof(rec));
    assert(lsStorageJournalAppend(&g_dev, ent, elen) == LS_OK);
    assert(lsStoreApplyEntry(&g_st, ent, elen) == LS_OK);
    LsSpoolRec w0, w1;
    assert(lsStoreFindSpoolRec(&g_st, 2, w0) == LS_OK);
    w1 = w0; w1.remaining_weight = 650.0f; w1.updated_at = 200;
    assert(lsPatchEncodeSpool(w0, w1, pay, sizeof(pay), &plen));
    elen = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, lsStoreNextSeq(&g_st),
                      id2, pay, (uint16_t)plen);
    assert(lsStorageJournalAppend(&g_dev, ent, elen) == LS_OK);
    assert(lsStoreApplyEntry(&g_st, ent, elen) == LS_OK);
    uint32_t tt = 80000;
    lsStorageStep(&g_dev, true, tt);
    assert(g_dev.wr_phase != LS_WR_IDLE);
    // The next change arrives while pieces are still being written.
    w0 = w1; w1.remaining_weight = 550.0f; w1.updated_at = 300;
    assert(lsPatchEncodeSpool(w0, w1, pay, sizeof(pay), &plen));
    elen = buildEntry(ent, sizeof(ent), LS_ENTRY_FIELDS, lsStoreNextSeq(&g_st),
                      id2, pay, (uint16_t)plen);
    assert(lsStorageJournalAppend(&g_dev, ent, elen) == LS_OK);
    assert(lsStoreApplyEntry(&g_st, ent, elen) == LS_OK);
    for (int i = 0; i < 2000 && g_dev.wr_phase != LS_WR_IDLE; i++) {
      tt += 5;
      lsStorageStep(&g_dev, true, tt);
    }
    assert(g_dev.wr_phase == LS_WR_IDLE);
    assert(g_dev.last_stand_seq == 2);   // the stand carries the numbers from its start
    assert(g_dev.store->seq == 3);       // the later change stays in the journal
    static LsStore st2; static LsArchiveIndex ar2; static LsStorage dev2;
    assert(boot(&dev2, &st2, &ar2, id2, &t) == LS_OK);
    LsSpoolRec got;
    assert(lsStoreFindSpoolRec(&st2, 2, got) == LS_OK);
    assert(got.remaining_weight == 550.0f && got.rev_seq == 3 && st2.seq == 3);
  }
  // ---- One 4 KB piece per loop pass, paused while busy or not calm ----
  {
    memset(&g_sim, 0, sizeof(g_sim));
    memset(&g_dev, 0, sizeof(g_dev));
    g_sim.card_present = 1;
    simArmCut(&g_sim, -1, false);
    simBind(&g_io, &g_sim);
    assert(lsStorageSetup(&g_io, &g_st, &g_arch, 0x123456789CULL, &g_dev) == LS_OK);
    uint32_t tt = 1000;
    pump(&g_dev, &tt, true);
    char id3[LS_INV_ID_CHARS + 1];
    strcpy(id3, g_st.inventory_id);
    LsSpoolRec sp = makeSpool(3, "KEY00003");
    sp.rev_seq = 1; sp.updated_at = 100;
    uint8_t rec[LS_SPOOL_RECORD_BYTES];
    assert(lsSpoolEncode(sp, rec, sizeof(rec)) == LS_OK);
    size_t elen = buildEntry(ent, sizeof(ent), LS_ENTRY_NEW_SPOOL, lsStoreNextSeq(&g_st),
                             id3, rec, sizeof(rec));
    assert(lsStorageJournalAppend(&g_dev, ent, elen) == LS_OK);
    assert(lsStoreApplyEntry(&g_st, ent, elen) == LS_OK);
    uint32_t now = 50000 + LS_STAND_MAX_AGE_MS + 200;
    lsStorageStep(&g_dev, false, now, true);  // busy beats deadline even at idle
    assert(g_dev.wr_phase == LS_WR_IDLE);
    now += 10;
    lsStorageStep(&g_dev, false, now, false);  // not calm, deadline reset? age 10
    assert(g_dev.wr_phase == LS_WR_IDLE);
    lsStorageStep(&g_dev, true, now + 10, false);
    assert(g_dev.wr_phase != LS_WR_IDLE && g_dev.wr_piece == 1);
    now += 15;
    lsStorageStep(&g_dev, true, now, false);
    assert(g_dev.wr_piece == 2);  // one 4 KB piece, not a burst
    const uint32_t piece_before = g_dev.wr_piece;
    now += 5;
    lsStorageStep(&g_dev, false, now, false);  // touch/job: pause before deadline
    assert(g_dev.wr_piece == piece_before);
    now += 5;
    lsStorageStep(&g_dev, true, now, true);   // tag/load: pause even if calm
    assert(g_dev.wr_piece == piece_before);
    now += LS_STAND_MAX_AGE_MS + 100;
    lsStorageStep(&g_dev, false, now, true);  // busy beats the 5 minute deadline
    assert(g_dev.wr_piece == piece_before);
    int passes = 0;
    while (g_dev.wr_phase != LS_WR_IDLE && passes < 4000) {
      const uint32_t p0 = g_dev.wr_piece, v0 = g_dev.wr_vpiece;
      now += 5;
      lsStorageStep(&g_dev, true, now, false);
      if (g_dev.wr_phase != LS_WR_IDLE) {
        assert(g_dev.wr_piece - p0 <= 1 && g_dev.wr_vpiece - v0 <= 1);
      }
      passes++;
    }
    assert(g_dev.wr_phase == LS_WR_IDLE && passes >= (int)LS_STATE_PIECES);
    assert(g_dev.last_stand_seq == 1);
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
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/local_store_entries.cpp"),
                    str(root / "src/services/local_store.cpp"),
                    str(root / "src/services/local_store_state.cpp"),
                    str(root / "src/services/local_storage.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local store storage: ok")
