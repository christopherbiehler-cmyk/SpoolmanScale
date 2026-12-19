"""CI interface test: compile the local Spoolman emulator with a tiny host HTTP
frame (POSIX sockets, in memory) and run the inventory contract checker against
it, writes included. The checker is cloned from
Niko11111/SpoolmanScale-Integration at the commit pinned in .github/workflows/
ci.yml into test/integration/ (or point INVENTORY_CHECKER at check_inventory.py).
Every MUST has to pass and no SHOULD warning may remain: a small catalog file
from the browser builder serves the light form of the filament database."""
import os
import socket
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
checker = Path(os.environ.get("INVENTORY_CHECKER",
                              str(root / "test/integration/check/check_inventory.py")))
if not checker.exists():
    print("inventory checker missing: clone Niko11111/SpoolmanScale-Integration at "
          "the commit pinned in ci.yml into test/integration/ or set INVENTORY_CHECKER "
          "to its check/check_inventory.py", file=sys.stderr)
    sys.exit(2)

source = r'''
#include "services/local_spoolman.h"
#include "services/local_store_internal.h"

#include <stdint.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

static LsStore g_st;
static LsArchiveIndex g_arch;
static char g_out[512 * 1024];
static char g_req[64 * 1024];

static int commitApply(void* ctx, const uint8_t* entry, size_t len) {
  LsStore* s = (LsStore*)ctx;
  return (int)lsStoreApplyEntry(s, entry, len);
}

static LsCatalogIo g_cio = { nullptr, nullptr, 0 };
static LsSpoolmanCtx g_ctx = { &g_st, &g_arch, commitApply, &g_st, g_cio, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr };
static uint8_t* g_cat = nullptr;
static uint32_t g_cat_size = 0;

static bool catRead(void*, uint32_t off, uint8_t* buf, uint32_t len) {
  if (off > g_cat_size || len > g_cat_size - off) return false;
  memcpy(buf, g_cat + off, len);
  return true;
}

static void seed(void) {
  lsStoreInit(&g_st, "7K3M9QPX", 0);
  lsArchiveInit(&g_arch);
  LsVendorRec v = {};
  v.id = 7; strcpy(v.ss_key, "KEYV0007"); strcpy(v.name, "Bambu Lab");
  v.valid = LS_VENV_EMPTY_SPOOL_WEIGHT; v.empty_spool_weight = 196.0f;
  if (lsStoreAddVendor(&g_st, v) != LS_OK) exit(2);
  LsFilamentRec f = {};
  f.id = 3; strcpy(f.ss_key, "KEYF0003"); f.vendor_id = 7;
  strcpy(f.material, "PLA"); strcpy(f.name, "Matte Black");
  strcpy(f.color_hex, "0055AA");
  f.density = 1.24f; f.diameter = 1.75f;
  f.valid = LS_FILV_WEIGHT | LS_FILV_SPOOL_WEIGHT | LS_FILV_EXTRUDER_TEMP | LS_FILV_BED_TEMP;
  f.weight = 1000.0f; f.spool_weight = 196.0f; f.extruder_temp = 210; f.bed_temp = 55;
  if (lsStoreAddFilament(&g_st, f) != LS_OK) exit(2);
  for (int n = 0; n < 3; n++) {
    LsSpoolRec s = {};
    s.id = (uint32_t)(12 + n);
    snprintf(s.ss_key, sizeof(s.ss_key), "KEY%05u", (unsigned)s.id);
    s.filament_id = 3;
    s.valid = LS_SPV_FILAMENT | LS_SPV_USED | LS_SPV_INITIAL | LS_SPV_SPOOL_WEIGHT;
    s.used_weight = 100.0f * n; s.initial_weight = 1000.0f; s.spool_weight = 196.0f;
    snprintf(s.location, sizeof(s.location), "%s", n == 0 ? "Shelf A" : "Shelf B");
    s.archived = (n == 2) ? 1 : 0;
    if (lsStoreAddSpool(&g_st, s) != LS_OK) exit(2);
  }
}

static long contentLength(const char* hdr, size_t hlen) {
  const char* p = hdr;
  while ((size_t)(p - hdr) < hlen) {
    const char* eol = strstr(p, "\r\n");
    if (!eol) break;
    if (strncasecmp(p, "Content-Length:", 15) == 0) return atol(p + 15);
    p = eol + 2;
  }
  return 0;
}

static void sendAll(int fd, const char* data, size_t len) {
  size_t off = 0;
  while (off < len) {
    ssize_t n = send(fd, data + off, len - off, 0);
    if (n <= 0) break;
    off += (size_t)n;
  }
}

static unsigned activeCount(void) {
  unsigned n = 0;
  for (int i = 0; i < (int)LS_MAX_ACTIVE_SPOOLS; i++) {
    LsSpoolRec s;
    if (lsStoreGetSpool(&g_st, i, s) == LS_OK && !s.archived) n++;
  }
  return n;
}

static void handle(int fd) {
  size_t len = 0, headerEnd = 0;
  long clen = 0;
  bool haveHeader = false;
  while (len + 1 < sizeof(g_req)) {
    ssize_t r = recv(fd, g_req + len, sizeof(g_req) - 1 - len, 0);
    if (r <= 0) break;
    len += (size_t)r;
    g_req[len] = '\0';
    if (!haveHeader) {
      char* he = strstr(g_req, "\r\n\r\n");
      if (he) {
        haveHeader = true;
        headerEnd = (size_t)(he - g_req) + 4;
        clen = contentLength(g_req, headerEnd);
        if (clen < 0) clen = 0;
      }
    }
    if (haveHeader && len >= headerEnd + (size_t)clen) break;
  }
  if (!haveHeader) return;
  char* sp1 = strchr(g_req, ' ');
  if (!sp1) return;
  *sp1 = '\0';
  const char* method = g_req;
  char* target = sp1 + 1;
  char* sp2 = strchr(target, ' ');
  if (sp2) *sp2 = '\0';
  char* qmark = strchr(target, '?');
  const char* query = nullptr;
  if (qmark) { *qmark = '\0'; query = qmark + 1; }
  const size_t avail = len > headerEnd ? len - headerEnd : 0;
  const size_t blen = (size_t)clen < avail ? (size_t)clen : avail;
  LsSpoolmanReq req = { method, target, query,
                        blen ? (const uint8_t*)(g_req + headerEnd) : nullptr, blen };
  const int status = lsSpoolmanHandle(g_ctx, req, g_out, sizeof(g_out));
  const bool listPath = strcmp(target, "/api/v1/spool") == 0 && strcmp(method, "GET") == 0;
  char hdr[320];
  int hl = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                    "Content-Length: %zu\r\nConnection: close\r\n",
                    status, status == 200 || status == 201 ? "OK" : "Error", strlen(g_out));
  if (listPath && status == 200) {
    hl += snprintf(hdr + hl, sizeof(hdr) - (size_t)hl, "x-total-count: %u\r\n", activeCount());
  }
  hl += snprintf(hdr + hl, sizeof(hdr) - (size_t)hl, "\r\n");
  sendAll(fd, hdr, (size_t)hl);
  sendAll(fd, g_out, strlen(g_out));
}

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  signal(SIGPIPE, SIG_IGN);
  seed();
  FILE* cf = fopen(argv[2], "rb");
  if (!cf) return 6;
  fseek(cf, 0, SEEK_END);
  g_cat_size = (uint32_t)ftell(cf);
  fseek(cf, 0, SEEK_SET);
  g_cat = (uint8_t*)malloc(g_cat_size);
  if (!g_cat || fread(g_cat, 1, g_cat_size, cf) != g_cat_size) return 6;
  fclose(cf);
  g_ctx.catalog.ctx = nullptr;
  g_ctx.catalog.read = catRead;
  g_ctx.catalog.size = g_cat_size;
  const int port = atoi(argv[1]);
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0) return 3;
  int one = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = htons((uint16_t)port);
  if (bind(srv, (struct sockaddr*)&addr, sizeof(addr)) != 0) return 4;
  if (listen(srv, 16) != 0) return 5;
  printf("ready\n");
  fflush(stdout);
  for (;;) {
    int fd = accept(srv, nullptr, nullptr);
    if (fd < 0) continue;
    handle(fd);
    close(fd);
  }
}
'''


def free_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


FIXTURE = [
    {"id": "fit-pla-red", "manufacturer": "Bambu Lab", "material": "PLA",
     "name": "Basic Red", "color_hex": "FF0000", "density": 1.24, "diameter": 1.75,
     "weight": 1000, "spool_weight": 250, "extruder_temp": 210, "bed_temp": 55},
    {"id": "fit-petg-black", "manufacturer": "Polymaker", "material": "PETG",
     "name": "PolyLite Black", "color_hex": "000000", "density": 1.25,
     "diameter": 1.75, "weight": 1000, "spool_weight": 140},
]
NODE = r'''
const fs = require('fs');
const cb = require(process.argv[2]);
const list = JSON.parse(fs.readFileSync(process.argv[3], 'utf8'));
const r = cb.buildFromFilaments(list, 1700000000);
fs.writeFileSync(process.argv[4], Buffer.from(r.bytes));
'''


def main() -> int:
    with tempfile.TemporaryDirectory() as tmp:
        t = Path(tmp)
        (t / "fix.json").write_text(__import__("json").dumps(FIXTURE))
        (t / "build.js").write_text(NODE)
        catalog = t / "catalog.bin"
        subprocess.run(["node", str(t / "build.js"), str(root / "tools/catalog_builder.js"),
                        str(t / "fix.json"), str(catalog)], check=True)
        cpp = Path(tmp) / "server.cpp"
        binary = Path(tmp) / "server"
        cpp.write_text(source)
        subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "src"),
                        str(cpp),
                        str(root / "src/services/local_store_format.cpp"),
                        str(root / "src/services/local_store_entries.cpp"),
                        str(root / "src/services/local_store.cpp"),
                        str(root / "src/services/local_store_state.cpp"),
                        str(root / "src/services/local_spoolman.cpp"),
                    str(root / "src/services/local_spoolman_body.cpp"),
                        str(root / "src/services/local_spoolman_json.cpp"),
                        str(root / "src/services/local_catalog.cpp"),
                        str(root / "src/services/material_family.cpp"),
                        "-o", str(binary)], check=True)
        port = free_port()
        server = subprocess.Popen([str(binary), str(port), str(catalog)], stdout=subprocess.PIPE, text=True)
        try:
            ready = server.stdout.readline().strip()
            if ready != "ready":
                print("server did not start", file=sys.stderr)
                return 1
            run = subprocess.run(
                [sys.executable, str(checker), f"http://127.0.0.1:{port}",
                 "--write", "--spool", "12", "--spool-b", "13"],
                capture_output=True, text=True, timeout=60)
            out = run.stdout + run.stderr
            print(out)
            if run.returncode != 0:
                print("check_inventory.py: MUST failed", file=sys.stderr)
                return 1
            if "0 MUST failed, 0 SHOULD warnings" not in out:
                print("check_inventory.py left warnings or no summary line", file=sys.stderr)
                return 1
        finally:
            server.terminate()
            try:
                server.wait(timeout=5)
            except subprocess.TimeoutExpired:
                server.kill()
    print("local inventory check: ok")
    return 0


if __name__ == "__main__":
    sys.exit(main())
