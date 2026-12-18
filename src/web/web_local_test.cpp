#include "web_local_test.h"

#if defined(LOCAL_TEST_ROUTES)

#include <Arduino.h>
#include <SD.h>
#include <WebServer.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>
#include <uri/UriBraces.h>

#include "hardware/local_storage_hw.h"
#include "hardware/sd_logger.h"
#include "services/local_export.h"
#include "web/web_access.h"

// Last: T() is a macro, and ArduinoJson uses T as a template parameter.
#include "lang.h"

// Test build only: a small HTTP bridge to the local emulator for the device
// test scripts (P6). Everything is behind GATE_MAINT.
static char* s_api_buf = nullptr;
static char* apiBuf() {
  if (!s_api_buf) s_api_buf = (char*)heap_caps_malloc(393216, MALLOC_CAP_SPIRAM);
  return s_api_buf;
}

static String queryOf(WebServer& srv) {
  String q;
  for (int i = 0; i < (int)srv.args(); i++) {
    if (srv.argName(i) == "plain" || srv.argName(i) == "file") continue;
    if (q.length()) q += '&';
    q += srv.argName(i);
    q += '=';
    q += srv.arg(i);
  }
  return q;
}

static void forward(WebServer& srv, const char* method, const String& path) {
  char* out = apiBuf();
  if (!out) { srv.send(500, "application/json", "{\"message\":\"no memory\",\"code\":\"LS-14\"}"); return; }
  const String body = srv.hasArg("plain") ? srv.arg("plain") : String();
  const String query = queryOf(srv);
  LsSpoolmanReq req = { method, path.c_str(), query.length() ? query.c_str() : nullptr,
                        (const uint8_t*)body.c_str(), body.length() };
  int status = 500;
  if (!localStorageHandle(req, out, 393216, &status)) status = 503;
  srv.send(status, "application/json", out);
}

static bool testExportSink(void* ctx, const char* data, size_t len) {
  ((WebServer*)ctx)->sendContent(data, len);
  return true;
}

static File s_imp_file;
static bool s_imp_file_ok = false;
static size_t s_imp_len = 0;
static bool s_imp_ok = false;
static bool s_imp_bad = false;
static char s_imp_err[96] = "";
#define LS_TEST_IMPORT_MAX (8u * 1024u * 1024u)

static void closeImportFile(bool remove_it) {
  if (s_imp_file_ok) { s_imp_file.close(); s_imp_file_ok = false; }
  if (remove_it) SD.remove(LS_IMPORT_TMP_PATH);
}

void localTestRoutes(WebServer& srv) {
  srv.on("/api/local/test/status", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    char out[384];
    localStorageTestJson(out, sizeof(out));
    srv.send(200, "application/json", out);
  });
  srv.on("/api/local/test/setup", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    localStorageTestRequestSetup();
    srv.send(202, "application/json", "{\"pending\":true}");
  });
  srv.on("/api/local/test/new", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    localStorageTestRequestNew();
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

  srv.on("/api/local/test/fault_write", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    const String mode = srv.arg("plain");
    const uint8_t m = mode == "1" ? 1 : mode == "2" ? 2 : 0;
    localStorageTestFailWrite(m);
    srv.send(200, "application/json", m ? (m == 2 ? "{\"fault\":\"journal\"}" : "{\"fault\":\"write\"}") : "{\"fault\":false}");
  });

  srv.on("/api/local/test/corrupt_stands", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    const bool ok = localStorageTestCorruptStands();
    srv.send(ok ? 200 : 404, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  srv.on("/api/local/test/corrupt_catalog", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    const bool ok = localStorageTestCorruptCatalog();
    srv.send(ok ? 200 : 404, "application/json", ok ? "{\"ok\":true}" : "{\"ok\":false}");
  });

  // C3: a fault is logged with its LS code and reported; the script checks the
  // code, the HTTP status and the log line.
  srv.on("/api/local/test/fault", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    String code = srv.arg("code");
    code.trim();
    if (!code.startsWith("LS-")) { srv.send(400, "application/json", "{\"error\":\"code\"}"); return; }
    int http = 500;
    if (code == "LS-04" || code == "LS-05") http = 500;
    else if (code == "LS-06") http = 503;
    else if (code == "LS-11") http = 422;
    else if (code == "LS-18") http = 422;
    else if (code == "LS-20") http = 503;
    logSDf("LS E %s forced by test route", code.c_str());
    char out[128];
    snprintf(out, sizeof(out), "{\"code\":\"%s\",\"http\":%d,\"logged\":true}", code.c_str(), http);
    srv.send(http, "application/json", out);
  });

  srv.on("/api/local/test/export", HTTP_GET, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    char* buf = apiBuf();
    if (!buf) { srv.send(500, "text/plain", "no memory"); return; }
    localInventoryLock();
    const LsStore* st = localInventoryStore();
    if (!st) { localInventoryUnlock(); srv.send(503, "text/plain", "not ready"); return; }
    srv.setContentLength(CONTENT_LENGTH_UNKNOWN);
    srv.send(200, "application/json", "");
    const time_t now = time(nullptr);
    LsExportOut eo = { now > 1000000000 ? (uint32_t)now : 0u, buf, 393216, testExportSink,
                       &srv, localExportHistory, nullptr };
    if (!lsExportWrite(st, eo)) srv.sendContent("{}");
    localInventoryUnlock();
    srv.sendContent("");
  });

  srv.on("/api/local/test/import", HTTP_POST, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    char out[256];
    if (s_imp_ok) {
      srv.send(200, "application/json", "{\"ok\":true}");
    } else {
      snprintf(out, sizeof(out), "{\"ok\":false,\"code\":\"LS-13\",\"msg\":\"%s\"}",
               s_imp_err[0] ? s_imp_err : "import");
      srv.send(422, "application/json", out);
    }
    s_imp_ok = false; s_imp_bad = false; s_imp_err[0] = '\0';
  }, [&srv]() {
    if (!webAllowed(srv, GATE_MAINT)) return;
    HTTPUpload& up = srv.upload();
    if (up.status == UPLOAD_FILE_START) {
      closeImportFile(true);
      s_imp_ok = false; s_imp_bad = false; s_imp_err[0] = '\0';
      s_imp_len = 0;
      s_imp_file = SD.open(LS_IMPORT_TMP_PATH, FILE_WRITE);
      s_imp_file_ok = (bool)s_imp_file;
      if (!s_imp_file_ok) {
        s_imp_bad = true;
        snprintf(s_imp_err, sizeof(s_imp_err), "open");
      }
      return;
    }
    if (s_imp_bad || !s_imp_file_ok) {
      if (up.status == UPLOAD_FILE_END || up.status == UPLOAD_FILE_ABORTED)
        closeImportFile(true);
      return;
    }
    if (up.status == UPLOAD_FILE_WRITE) {
      if (s_imp_len + up.currentSize > LS_TEST_IMPORT_MAX) {
        s_imp_bad = true;
        snprintf(s_imp_err, sizeof(s_imp_err), "file too large");
        closeImportFile(true);
        return;
      }
      if (s_imp_file.write(up.buf, up.currentSize) != up.currentSize) {
        s_imp_bad = true;
        snprintf(s_imp_err, sizeof(s_imp_err), "write");
        closeImportFile(true);
        return;
      }
      s_imp_len += up.currentSize;
    } else if (up.status == UPLOAD_FILE_END) {
      if (s_imp_file_ok) { s_imp_file.close(); s_imp_file_ok = false; }
      if (!s_imp_bad)
        s_imp_ok = localInventoryImportFile(LS_IMPORT_TMP_PATH, s_imp_err,
                                            sizeof(s_imp_err)) == LS_OK;
      SD.remove(LS_IMPORT_TMP_PATH);
    } else if (up.status == UPLOAD_FILE_ABORTED) {
      s_imp_bad = true;
      snprintf(s_imp_err, sizeof(s_imp_err), "aborted");
      closeImportFile(true);
    }
  });

  // Inventory contract routes for the test scripts (N-14).
  srv.on("/api/v1/health", HTTP_GET, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "GET", "/api/v1/health"); });
  srv.on("/api/v1/info", HTTP_GET, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "GET", "/api/v1/info"); });
  srv.on("/api/v1/vendor", HTTP_POST, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "POST", "/api/v1/vendor"); });
  srv.on("/api/v1/filament", HTTP_POST, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "POST", "/api/v1/filament"); });
  srv.on("/api/v1/tag/scan", HTTP_POST, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "POST", "/api/v1/tag/scan"); });
  srv.on("/api/v1/spool", HTTP_GET, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "GET", "/api/v1/spool"); });
  srv.on("/api/v1/spool", HTTP_POST, [&srv]() { if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return; forward(srv, "POST", "/api/v1/spool"); });
  srv.on(UriBraces("/api/v1/spool/{}"), HTTP_ANY, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    String m = srv.method() == HTTP_GET ? "GET" : srv.method() == HTTP_PATCH ? "PATCH" :
               srv.method() == HTTP_DELETE ? "DELETE" : "POST";
    String path = String("/api/v1/spool/") + srv.pathArg(0);
    forward(srv, m.c_str(), path);
  });
  srv.on(UriBraces("/api/v1/spool/{}/measure"), HTTP_PUT, [&srv]() {
    if (!webRequire(srv, GATE_MAINT, T(STR_W_NAV_LOGS))) return;
    String path = String("/api/v1/spool/") + srv.pathArg(0) + "/measure";
    forward(srv, "PUT", path);
  });
}

#endif
