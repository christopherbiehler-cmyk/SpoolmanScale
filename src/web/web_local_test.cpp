#include "web_local_test.h"

#if defined(LOCAL_TEST_ROUTES)

#include <stdio.h>

#include "hardware/local_storage_hw.h"
#include "web/web_access.h"

// Last: T() is a macro, and ArduinoJson uses T as a template parameter.
#include "lang.h"

void localTestRoutes(WebServer& srv) {
  srv.on("/api/local/test/status", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    char out[288];
    localStorageTestJson(out, sizeof(out));
    srv.send(200, "application/json", out);
  });
  srv.on("/api/local/test/setup", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    localStorageTestRequestSetup();
    srv.send(202, "application/json", "{\"pending\":true}");
  });
  srv.on("/api/local/test/state", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    if (!localStorageTestRequestState()) {
      srv.send(409, "application/json", "{\"error\":\"storage not set up\"}");
      return;
    }
    srv.send(202, "application/json", "{\"pending\":true}");
  });
}

#endif
