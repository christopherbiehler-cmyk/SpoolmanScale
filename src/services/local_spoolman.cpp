#include "services/local_spoolman.h"

#if defined(ESP_PLATFORM)
#include <esp_heap_caps.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "services/local_spoolman_json.h"
#include "services/local_spoolman_query.h"
#include "services/local_spoolman_body.h"

static char s_last_code[6] = "";

void lsSpoolmanLastError(const LsSpoolmanCtx& ctx, char code[6]) {
  (void)ctx;
  if (!code) return;
  memcpy(code, s_last_code, 5);
  code[5] = '\0';
}

static void setErr(const char* code) {
  if (code) snprintf(s_last_code, sizeof(s_last_code), "%s", code);
  else s_last_code[0] = '\0';
}

#include "local_spoolman_core.inc"
#include "local_spoolman_fields.inc"
#include "local_spoolman_tags.inc"
#include "local_spoolman_routes_entities.inc"
#include "local_spoolman_routes_spools.inc"
#include "local_spoolman_routes_misc.inc"

int lsSpoolmanHandle(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, char* out, size_t out_size) {
  Jw w;
  jwInit(&w, out, out_size);
  if (!ctx.store || !req.method || !req.path || !out || out_size == 0)
    return err(&w, 500, "LS-14", "store missing");
  setErr(nullptr);
  for (size_t i = 0; i < sizeof(ROUTES) / sizeof(ROUTES[0]); i++) {
    const LsRoute& r = ROUTES[i];
    if (strcmp(req.method, r.method) != 0) continue;
    if (!routePathMatches(r, req.path)) continue;
    return r.fn(ctx, req, w);
  }
  return err(&w, 404, "", "unknown route");
}
