"""Compile the local Spoolman emulator and check the routes of the inventory
contract (spec.md section 9): health, info, spool list with archived filter,
single spool, field definitions, native tag scan and link, location, vendor
and filament create, spool create, PATCH with the conflict number, measure,
the LS codes of the error body and 404/501 for unknown or unbuilt routes
(services/local_spoolman.cpp)."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "services/local_spoolman.h"
#include "services/local_spoolman_stream.h"
#include "services/local_list_stream.h"
#include "services/local_store_internal.h"
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static LsStore g_st;
static LsArchiveIndex g_arch;

static int commitApply(void* ctx, const uint8_t* entry, size_t len) {
  LsStore* s = (LsStore*)ctx;
  return (int)lsStoreApplyEntry(s, entry, len);
}

static int call(LsSpoolmanCtx& c, const char* method, const char* path, const char* query,
                const char* body, char* out, size_t out_size) {
  LsSpoolmanReq req = { method, path, query, (const uint8_t*)body,
                        body ? strlen(body) : 0 };
  return lsSpoolmanHandle(c, req, out, out_size);
}

int main() {
  lsStoreInit(&g_st, "7K3M9QPX", 0);
  lsArchiveInit(&g_arch);

  LsVendorRec v = {};
  v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  v.valid = LS_VENV_EMPTY_SPOOL_WEIGHT; v.empty_spool_weight = 196.0f;
  assert(lsStoreAddVendor(&g_st, v) == LS_OK);
  LsFilamentRec f = {};
  f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.material, "PLA"); strcpy(f.name, "Matte Black");
  f.density = 1.24f; f.diameter = 1.75f; f.valid |= LS_FILV_SPOOL_WEIGHT; f.spool_weight = 196.0f;
  assert(lsStoreAddFilament(&g_st, f) == LS_OK);
  LsSpoolRec s = {};
  s.id = 12; strcpy(s.ss_key, "KEY00012"); s.filament_id = 3;
  s.valid = LS_SPV_FILAMENT | LS_SPV_USED | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
  s.used_weight = 0.0f; s.initial_weight = 1000.0f; s.spool_weight = 196.0f;
  strcpy(s.location, "Shelf A");
  assert(lsStoreAddSpool(&g_st, s) == LS_OK);

  LsCatalogIo cio = { nullptr, nullptr, 0 };
  LsSpoolmanCtx ctx = { &g_st, &g_arch, commitApply, &g_st, cio, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
  char out[2048];

  // health / info
  assert(call(ctx, "GET", "/api/v1/health", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(call(ctx, "GET", "/api/v1/info", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "0.27.1") != nullptr);

  // field list is empty before any definition
  assert(call(ctx, "GET", "/api/v1/field/spool", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strcmp(out, "[]") == 0);

  // spool list: active only
  assert(call(ctx, "GET", "/api/v1/spool", "allow_archived=false", nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "\"id\":12") != nullptr);
  assert(strstr(out, "\"archived\":false") != nullptr);

  // single spool
  assert(call(ctx, "GET", "/api/v1/spool/12", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "\"remaining_weight\":1000") != nullptr);
  assert(strstr(out, "Shelf A") != nullptr);
  // url field (label QR link) and the move search by extra.ss_key
  ctx.base_url = "http://scale.local";
  assert(call(ctx, "GET", "/api/v1/spool/12", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "http://scale.local/s/KEY00012") != nullptr);
  ctx.base_url = nullptr;
  assert(call(ctx, "GET", "/api/v1/spool", "extra.ss_key=%22KEY00012%22", nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "\"id\":12") != nullptr);
  assert(call(ctx, "GET", "/api/v1/spool/999", nullptr, nullptr, out, sizeof(out)) == 404);

  // streaming list equals the buffered list
  {
    char work[2048];
    LsSpoolmanListStream* ls = nullptr;
    LsSpoolmanListBegin b = { &ctx, "allow_archived=false", work, sizeof(work) };
    assert(lsSpoolmanListBegin(b, &ls));
    char* dst = out; size_t used = 0;
    for (;;) {
      const char* d = nullptr; size_t l = 0;
      const int r = lsSpoolmanListStep(ls, &d, &l);
      if (r == 1) break;
      assert(r == 0);
      if (used + l < sizeof(out)) { memcpy(dst + used, d, l); used += l; }
    }
    lsSpoolmanListEnd(ls);
    dst[used] = '\0';
    assert(strstr(dst, "\"id\":12") != nullptr);
  }

  // vendor / filament lists
  assert(call(ctx, "GET", "/api/v1/vendor", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "Bambu Lab") != nullptr);
  assert(call(ctx, "GET", "/api/v1/filament", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "Matte Black") != nullptr);

  // location
  assert(call(ctx, "GET", "/api/v1/location", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "Shelf A") != nullptr);

  // streaming filament/vendor/location lists match the buffered lists
  {
    char work[2048];
    const char* want[3] = { "Matte Black", "Bambu Lab", "Shelf A" };
    const LsListKind kind[3] = { LS_LIST_FILAMENT, LS_LIST_VENDOR, LS_LIST_LOCATION };
    for (int k = 0; k < 3; k++) {
      LsListStream* ls = nullptr;
      LsListBegin b = { &ctx, nullptr, kind[k], work, sizeof(work) };
      assert(lsListBegin(b, &ls));
      char* dst = out; size_t used = 0;
      for (;;) {
        const char* d = nullptr; size_t l = 0;
        const int r = lsListStep(ls, &d, &l);
        if (r == 1) break;
        assert(r == 0);
        if (used + l < sizeof(out)) { memcpy(dst + used, d, l); used += l; }
      }
      lsListEnd(ls);
      dst[used] = '\0';
      assert(strstr(dst, want[k]) != nullptr);
    }
  }

  // native tags: reader, scan before link, link, scan after, search
  assert(call(ctx, "GET", "/api/v1/tag/reader", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(call(ctx, "POST", "/api/v1/tag/scan", nullptr, "{\"uid\":\"04:A1:B2:C3:D4:E5:F6\"}", out, sizeof(out)) == 200);
  assert(strstr(out, "null") != nullptr);
  assert(call(ctx, "POST", "/api/v1/spool/12/tag", nullptr, "{\"uid\":\"04:A1:B2:C3:D4:E5:F6\"}", out, sizeof(out)) == 200);
  assert(call(ctx, "POST", "/api/v1/tag/scan", nullptr, "{\"uid\":\"04:A1:B2:C3:D4:E5:F6\"}", out, sizeof(out)) == 200);
  assert(strstr(out, "\"matched_spool_id\":12") != nullptr);
  assert(call(ctx, "GET", "/api/v1/spool", "allow_archived=false&tag=04A1B2C3D4E5F6", nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "\"id\":12") != nullptr);
  // linking the same tag to another spool answers 409 with spool_id
  assert(call(ctx, "POST", "/api/v1/spool", nullptr,
              "{\"filament_id\":3,\"initial_weight\":1000,\"spool_weight\":196,\"remaining_weight\":1000}",
              out, sizeof(out)) == 201);
  int other = atoi(out + 2);  // "{\"id\":13...": skip to the id digits
  {
    const char* p = strstr(out, "\"id\":");
    other = p ? atoi(p + 5) : 0;
  }
  assert(other != 0 && other != 12);
  char linkbody[96];
  snprintf(linkbody, sizeof(linkbody), "{\"uid\":\"04:A1:B2:C3:D4:E5:F6\"}");
  assert(call(ctx, "POST", "/api/v1/spool/13/tag", nullptr, linkbody, out, sizeof(out)) == 409);
  assert(strstr(out, "spool_id") != nullptr);
  (void)other;

  // streaming desc sort and limit match the buffered desc order
  {
    assert(call(ctx, "GET", "/api/v1/spool", "allow_archived=false&sort=id:desc", nullptr, out, sizeof(out)) == 200);
    const char* id12 = strstr(out, "\"id\":12");
    const char* id13 = strstr(out, "\"id\":13");
    assert(id12 != nullptr && id13 != nullptr && id13 < id12);

    char work[2048];
    LsSpoolmanListStream* ls = nullptr;
    LsSpoolmanListBegin b = { &ctx, "allow_archived=false&sort=id:desc&limit=1", work, sizeof(work) };
    assert(lsSpoolmanListBegin(b, &ls));
    char* dst = out; size_t used = 0;
    for (;;) {
      const char* d = nullptr; size_t l = 0;
      const int r = lsSpoolmanListStep(ls, &d, &l);
      if (r == 1) break;
      assert(r == 0);
      if (used + l < sizeof(out)) { memcpy(dst + used, d, l); used += l; }
    }
    lsSpoolmanListEnd(ls);
    dst[used] = '\0';
    assert(strstr(dst, "\"id\":13") != nullptr);
    assert(strstr(dst, "\"id\":12") == nullptr);
  }

  // field definition create + list
  assert(call(ctx, "POST", "/api/v1/field/spool/ss_key", nullptr,
              "{\"name\":\"Key\",\"field_type\":\"text\",\"default_value\":\"\\\"\\\"\"}",
              out, sizeof(out)) == 200);
  assert(call(ctx, "GET", "/api/v1/field/spool", nullptr, nullptr, out, sizeof(out)) == 200);
  assert(strstr(out, "ss_key") != nullptr);

  // PATCH remaining without a number: never rejected
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"remaining_weight\":812}", out, sizeof(out)) == 200);
  assert(strstr(out, "\"remaining_weight\":812") != nullptr);
  // PATCH with a stale rev_seq answers 409 LS-19
  assert(call(ctx, "PATCH", "/api/v1/spool/12", nullptr,
              "{\"remaining_weight\":1,\"rev_seq\":0}", out, sizeof(out)) == 409);
  assert(strstr(out, "LS-19") != nullptr);
  // measure: gross 1008 minus tare 196 = 812
  assert(call(ctx, "PUT", "/api/v1/spool/12/measure", nullptr, "{\"weight\":1008}", out, sizeof(out)) == 200);
  assert(strstr(out, "\"remaining_weight\":812") != nullptr);

  // not built / unknown routes
  assert(call(ctx, "PUT", "/api/v1/spool/12/use", nullptr, "{}", out, sizeof(out)) == 501);
  assert(call(ctx, "GET", "/api/v1/external/manufacturer", nullptr, nullptr, out, sizeof(out)) == 404);
  assert(call(ctx, "GET", "/api/v1/does/not/exist", nullptr, nullptr, out, sizeof(out)) == 404);

  // error side channel
  char code[6];
  call(ctx, "PATCH", "/api/v1/spool/12", nullptr, "{\"remaining_weight\":1,\"rev_seq\":0}", out, sizeof(out));
  lsSpoolmanLastError(ctx, code);
  assert(strcmp(code, "LS-19") == 0);
  // 400 active spools full: create answers 422 LS-09 and does not consume a seq
  {
    static LsStore full;
    lsStoreInit(&full, "7K3M9QPX", 0);
    for (uint32_t i = 0; i < LS_MAX_ACTIVE_SPOOLS; i++) {
      LsSpoolRec x = {};
      x.id = i + 1;
      lsKeyMake((uint64_t)i + 1, x.ss_key);
      x.filament_id = 3;
      assert(lsStoreAddSpool(&full, x) == LS_OK);
    }
    LsSpoolmanCtx fctx = ctx;
    fctx.store = &full;
    const uint32_t before = full.seq;
    assert(call(fctx, "POST", "/api/v1/spool", nullptr, "{\"filament_id\":3}", out, sizeof(out)) == 422);
    assert(strstr(out, "LS-09") != nullptr);
    assert(full.seq == before);
    lsSpoolmanLastError(fctx, code);
    assert(strcmp(code, "LS-09") == 0);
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
print("local spoolman: ok")
