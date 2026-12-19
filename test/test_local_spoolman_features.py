"""Host test: Spoolman 0.27.1 behaviour of the local emulator: tag table
(unlimited tags per spool, filament tags, one owner per UID with 409), measure
semantics (tare chain, clamp at the empty spool, lifting initial_weight,
first_used/last_used), comments, JSON-encoded extra fields with field
definitions and PATCH merge/null, spool/filament price and settings."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "services/local_spoolman.h"
#include "services/local_spoolman_stream.h"
#include "services/local_spoolman_json.h"
#include "services/local_store_internal.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

static LsStore g_st;
static LsArchiveIndex g_arch;
static uint8_t g_state[LS_STATE_BYTES];

static int commitApply(void* ctx, const uint8_t* entry, size_t len) {
  return (int)lsStoreApplyEntry((LsStore*)ctx, entry, len);
}

static bool archiveRead(void* ctx, uint32_t slot, LsSpoolRec* sp, LsFilamentRec* fil,
                        LsVendorRec* ven) {
  (void)ctx;
  if (slot >= g_arch.count) return false;
  memset(sp, 0, sizeof(*sp));
  memset(fil, 0, sizeof(*fil));
  memset(ven, 0, sizeof(*ven));
  sp->id = g_arch.entries[slot].spool_id;
  lsArchiveIndexEntryKey(&g_arch.entries[slot], sp->ss_key);
  sp->filament_id = 3;
  sp->archived = 1;
  sp->valid = LS_SPV_FILAMENT | LS_SPV_INITIAL | LS_SPV_USED;
  sp->initial_weight = 1000.0f;
  return true;
}

static int archiveFindId(void* ctx, uint32_t id) {
  (void)ctx;
  return lsArchiveFindByNumber(&g_arch, id);
}

static LsSpoolmanCtx makeCtx() {
  LsCatalogIo cio = { nullptr, nullptr, 0 };
  return { &g_st, &g_arch, commitApply, &g_st, cio, nullptr, nullptr, nullptr, nullptr,
           nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
}

static int call(LsSpoolmanCtx& c, const char* method, const char* path, const char* query,
                const char* body, char* out, size_t out_size) {
  LsSpoolmanReq req = { method, path, query, (const uint8_t*)body,
                        body ? strlen(body) : 0 };
  return lsSpoolmanHandle(c, req, out, out_size);
}

static std::string get(LsSpoolmanCtx& c, const char* path) {
  char out[8192];
  assert(call(c, "GET", path, nullptr, nullptr, out, sizeof(out)) == 200);
  return std::string(out);
}

static void seed() {
  LsVendorRec v = {};
  v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  v.valid = LS_VENV_EMPTY_SPOOL_WEIGHT; v.empty_spool_weight = 196.0f;
  assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  LsFilamentRec f = {};
  f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.material, "PLA"); strcpy(f.name, "Matte Black");
  f.density = 1.24f; f.diameter = 1.75f;
  f.valid = LS_FILV_WEIGHT; f.weight = 1000.0f;
  assert(lsStoreAddFilament(&g_st, f) == LS_OK);
  LsSpoolRec s = {};
  s.id = 12; strcpy(s.ss_key, "KEY00012"); s.filament_id = 3;
  s.valid = LS_SPV_FILAMENT | LS_SPV_INITIAL | LS_SPV_USED;
  s.initial_weight = 1000.0f; s.used_weight = 0.0f;
  strcpy(s.location, "Shelf A");
  assert(lsStoreAddSpool(&g_st, s) == LS_OK);
}

int main() {
  lsStoreInit(&g_st, "7K3M9QPX", 0);
  lsArchiveInit(&g_arch);
  seed();
  LsSpoolmanCtx ctx = makeCtx();
  ctx.archive_read = archiveRead;
  ctx.archive_find_id = archiveFindId;
  char out[8192];

  // PSRAM budget of the compact hot store + slim archive index.
  assert(sizeof(LsStore) + sizeof(LsArchiveIndex) < 350000u);

  // ---- field definitions and extra fields ----
  assert(call(ctx, "POST", "/api/v1/field/spool/note", nullptr,
              "{\"name\":\"Note\",\"field_type\":\"text\",\"default_value\":\"\\\"\\\"\","
              "\"unit\":\"g\",\"order\":2,\"choices\":[\"a\",\"b\"],\"multi_choice\":true}",
              out, sizeof(out)) == 200);
  assert(call(ctx, "GET", "/api/v1/field/spool/note", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "\"choices\":[\"a\",\"b\"]") != nullptr);
  assert(strstr(out, "\"multi_choice\":true") != nullptr);
  assert(strstr(out, "\"order\":2") != nullptr);
  assert(strstr(out, "\"unit\":\"g\"") != nullptr);
  assert(strstr(out, "\"entity_type\":\"spool\"") != nullptr);
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr,
              "{\"extra\":{\"note\":\"\\\"hello\\\"\",\"app_id\":\"\\\"app-1\\\"\"}}",
              out, sizeof(out)) == 200);
  std::string body = get(ctx, "/api/v1/spool/12");
  assert(body.find("\"note\":\"\\\"hello\\\"\"") != std::string::npos);
  assert(body.find("\"app_id\":\"\\\"app-1\\\"\"") != std::string::npos);
  assert(body.find("\"ss_key\":\"KEY00012\"") != std::string::npos);
  // PATCH extra merges per key and null removes one key only.
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr,
              "{\"extra\":{\"note\":null}}", out, sizeof(out)) == 200);
  body = get(ctx, "/api/v1/spool/12");
  assert(body.find("\"note\"") == std::string::npos);
  assert(body.find("\"app_id\":\"\\\"app-1\\\"\"") != std::string::npos);
  // unknown extra key is refused
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr,
              "{\"extra\":{\"bogus\":\"x\"}}", out, sizeof(out)) == 400);
  // field values endpoint
  assert(call(ctx, "GET", "/api/v1/field/spool/note/values", nullptr, nullptr, out, sizeof(out)) == 200);
  // DELETE field definition
  assert(call(ctx, "DELETE", "/api/v1/field/spool/note", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(call(ctx, "GET", "/api/v1/field/spool/note", nullptr, nullptr, out, sizeof(out)) == 404);

  // ---- comments on all three ----
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"comment\":\"Spool note\"}", out, sizeof(out)) == 200);
  assert(call(ctx, "PATCH", "/api/v1/filament/3", nullptr, "{\"comment\":\"Fil note\"}", out, sizeof(out)) == 200);
  assert(call(ctx, "PATCH", "/api/v1/vendor/7", nullptr, "{\"comment\":\"Vendor note\"}", out, sizeof(out)) == 200);
  body = get(ctx, "/api/v1/spool/12");
  assert(body.find("\"comment\":\"Spool note\"") != std::string::npos);
  assert(body.find("\"comment\":\"Fil note\"") != std::string::npos);
  assert(body.find("\"comment\":\"Vendor note\"") != std::string::npos);
  {
    char big[1400];
    strcpy(big, "{\"comment\":\"");
    memset(big + 12, 'a', 1025);
    strcpy(big + 12 + 1025, "\"}");
    assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, big, out, sizeof(out)) == 422);
  }
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"comment\":null}", out, sizeof(out)) == 200);
  assert(get(ctx, "/api/v1/spool/12").find("\"comment\":null") == std::string::npos);

  // ---- prices and settings ----
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"price\":24.5}", out, sizeof(out)) == 200);
  assert(get(ctx, "/api/v1/spool/12").find("\"price\":24.5") != std::string::npos);
  assert(call(ctx, "PATCH", "/api/v1/filament/3", nullptr, "{\"price\":19.9}", out, sizeof(out)) == 200);
  assert(get(ctx, "/api/v1/filament/3").find("\"price\":19.9") != std::string::npos);
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"price\":null}", out, sizeof(out)) == 200);
  assert(call(ctx, "POST", "/api/v1/setting/currency", nullptr, "{\"value\":\"\\\"USD\\\"\"}", out, sizeof(out)) == 200);
  assert(strstr(out, "\"key\":\"currency\"") && strstr(out, "USD"));
  assert(call(ctx, "POST", "/api/v1/setting/round_prices", nullptr, "{\"value\":true}", out, sizeof(out)) == 200);
  assert(strstr(out, "\"value\":\"true\"") != nullptr);
  assert(call(ctx, "GET", "/api/v1/setting/", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "base_url") && strstr(out, "currency") && strstr(out, "round_prices"));
  ctx.base_url = "http://scale.local";
  assert(call(ctx, "GET", "/api/v1/setting/base_url", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "http://scale.local") != nullptr);
  {
    assert(lsStateEncode(&g_st, g_state, sizeof(g_state)) == LS_STATE_BYTES);
    static LsStore restarted;
    assert(lsStateDecode(&restarted, g_state, sizeof(g_state)) == LS_OK);
    assert(strcmp(restarted.setting_currency, "USD") == 0 && restarted.setting_round_prices == 1);
  }

  // ---- tags: unlimited per spool, filament tags, one owner per UID ----
  assert(call(ctx, "POST", "/api/v1/spool/12/tag", nullptr,
              "{\"uid\":\"04:01:02:03:04:05:06\",\"format\":\"ntag\"}", out, sizeof(out)) == 200);
  assert(call(ctx, "POST", "/api/v1/spool/12/tag", nullptr,
              "{\"uid\":\"04:01:02:03:04:05:07\",\"format\":\"bambu\"}", out, sizeof(out)) == 200);
  assert(call(ctx, "POST", "/api/v1/spool/12/tag", nullptr,
              "{\"uid\":\"04:01:02:03:04:05:08\",\"format\":\"free text\"}", out, sizeof(out)) == 200);
  body = get(ctx, "/api/v1/spool/12");
  assert(body.find("04010203040506") != std::string::npos);
  assert(body.find("04010203040507") != std::string::npos);
  assert(body.find("04010203040508") != std::string::npos);
  assert(body.find("\"format\":\"free text\"") != std::string::npos);
  assert(body.find("\"added\":\"") != std::string::npos);
  // create a second spool for conflict checks
  assert(call(ctx, "POST", "/api/v1/spool", nullptr,
              "{\"filament_id\":3,\"initial_weight\":1000,\"used_weight\":0}", out, sizeof(out)) == 201);
  int sp2 = atoi(strstr(out, "\"id\":") + 5);
  assert(sp2 > 12);
  char path[64], tb[128];
  snprintf(path, sizeof(path), "/api/v1/spool/%d/tag", sp2);
  assert(call(ctx, "POST", path, nullptr, "{\"uid\":\"04010203040506\"}", out, sizeof(out)) == 409);
  assert(strstr(out, "\"spool_id\":12") != nullptr);
  // filament tag route GET/POST/DELETE and conflict names filament_id
  assert(call(ctx, "POST", "/api/v1/filament/3/tag", nullptr,
              "{\"uid\":\"AA:BB:CC:DD:EE:FF:01\",\"format\":\"ntag\"}", out, sizeof(out)) == 200);
  assert(call(ctx, "GET", "/api/v1/filament/3/tag", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "AABBCCDDEEFF01") != nullptr);
  assert(call(ctx, "POST", "/api/v1/spool/12/tag", nullptr,
              "{\"uid\":\"AABBCCDDEEFF01\"}", out, sizeof(out)) == 409);
  assert(strstr(out, "\"filament_id\":3") != nullptr);
  assert(call(ctx, "DELETE", "/api/v1/filament/3/tag/AA:BB:CC:DD:EE:FF:01", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(call(ctx, "DELETE", "/api/v1/spool/12/tag/04:01:02:03:04:05:08", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(call(ctx, "POST", "/api/v1/tag/scan", nullptr, "{\"uid\":\"04010203040506\"}", out, sizeof(out)) == 200);
  assert(strstr(out, "\"matched_spool_id\":12") != nullptr);
  (void)tb;

  // ---- measure: tare chain, clamp, lift initial, timestamps ----
  // spool 12 has no spool_weight/filament spool_weight -> vendor tare 196.
  assert(call(ctx, "PUT", "/api/v1/spool/12/measure", nullptr, "{\"weight\":796}", out, sizeof(out)) == 200);
  body = get(ctx, "/api/v1/spool/12");
  assert(body.find("\"remaining_weight\":600") != std::string::npos);
  assert(body.find("\"used_weight\":400") != std::string::npos);
  assert(body.find("\"first_used\":\"") != std::string::npos);
  assert(body.find("\"last_used\":\"") != std::string::npos);
  assert(body.find("\"used_length\":") != std::string::npos);
  assert(body.find("\"remaining_length\":") != std::string::npos);
  // heavier than initial lifts initial_weight and resets used to 0
  assert(call(ctx, "PUT", "/api/v1/spool/12/measure", nullptr, "{\"weight\":1396}", out, sizeof(out)) == 200);
  body = get(ctx, "/api/v1/spool/12");
  assert(body.find("\"initial_weight\":1200") != std::string::npos);
  assert(body.find("\"used_weight\":0") != std::string::npos);
  assert(body.find("\"remaining_weight\":1200") != std::string::npos);
  // below the empty spool clamps at 0 remaining
  assert(call(ctx, "PUT", "/api/v1/spool/12/measure", nullptr, "{\"weight\":50}", out, sizeof(out)) == 200);
  body = get(ctx, "/api/v1/spool/12");
  assert(body.find("\"remaining_weight\":0") != std::string::npos);
  assert(body.find("\"used_weight\":1200") != std::string::npos);
  // spool_weight wins over the vendor tare
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"initial_weight\":1000,\"used_weight\":0,\"spool_weight\":250}", out, sizeof(out)) == 200);
  assert(call(ctx, "PUT", "/api/v1/spool/12/measure", nullptr, "{\"weight\":750}", out, sizeof(out)) == 200);
  assert(get(ctx, "/api/v1/spool/12").find("\"remaining_weight\":500") != std::string::npos);
  // filament spool_weight is the middle link of the tare chain
  assert(call(ctx, "PATCH", "/api/v1/filament/3", nullptr, "{\"spool_weight\":300}", out, sizeof(out)) == 200);
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"spool_weight\":null}", out, sizeof(out)) == 200);
  assert(call(ctx, "PUT", "/api/v1/spool/12/measure", nullptr, "{\"weight\":800}", out, sizeof(out)) == 200);
  assert(get(ctx, "/api/v1/spool/12").find("\"remaining_weight\":500") != std::string::npos);

  // ---- streaming list desc with archive and tags ----
  {
    LsSpoolRec old = {};
    old.id = 5; strcpy(old.ss_key, "KEY00005"); old.filament_id = 3;
    old.valid = LS_SPV_FILAMENT | LS_SPV_INITIAL | LS_SPV_USED;
    old.initial_weight = 1000.0f; old.rev_seq = 9;
    assert(lsArchiveIndexAdd(&g_arch, old) == LS_OK);
    assert(lsStoreTagAdd(&g_st, "04CC000000000005", LS_TYPE_SPOOL, 5, "bambu", 123) == LS_OK);
    assert(call(ctx, "POST", "/api/v1/tag/scan", nullptr, "{\"uid\":\"04cc000000000005\"}", out, sizeof(out)) == 200);
    assert(strstr(out, "\"matched_spool_id\":5") != nullptr);
    assert(strstr(out, "\"archived\":true") != nullptr);
    char work[2048];
    LsSpoolmanListStream* ls = nullptr;
    LsSpoolmanListBegin b = { &ctx, "allow_archived=true&sort=id:desc&limit=3", work, sizeof(work) };
    assert(lsSpoolmanListBegin(b, &ls));
    char dst[8192]; size_t used = 0;
    for (;;) {
      const char* d = nullptr; size_t l = 0;
      const int r = lsSpoolmanListStep(ls, &d, &l);
      if (r == 1) break;
      assert(r == 0);
      if (used + l < sizeof(dst)) { memcpy(dst + used, d, l); used += l; }
    }
    lsSpoolmanListEnd(ls);
    dst[used] = '\0';
    const char* pa = strstr(dst, "\"id\":13");
    const char* pb = strstr(dst, "\"id\":12");
    const char* pc = strstr(dst, "\"id\":5");
    assert(pa && pb && pc);
    assert(pa < pb && pb < pc);
    assert(strstr(dst, "\"archived\":true") != nullptr);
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
                    str(root / "src/services/local_spoolman.cpp"),
                    str(root / "src/services/local_spoolman_body.cpp"),
                    str(root / "src/services/local_spoolman_stream.cpp"),
                    str(root / "src/services/local_list_stream.cpp"),
                    str(root / "src/services/local_spoolman_json.cpp"),
                    str(root / "src/services/local_catalog.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local spoolman features: ok")
