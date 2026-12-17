"""Catalogue format shared test: the browser builder (tools/catalog_builder.js,
run in Node) writes the compact catalog file from a SpoolmanDB sample and the
C++ reader (services/local_catalog.cpp) reads the same file: index and one
maker/material list. Also proves the JS embedded in the firmware matches the
JS file (src/web/catalog_builder_js.h)."""
import json
import subprocess
import sys
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
builder_js = root / "tools/catalog_builder.js"
embedded_h = root / "src/web/catalog_builder_js.h"

fixture = [
    {"id": "bambu-pla-basic-red", "manufacturer": "Bambu Lab", "material": "PLA",
     "name": "Basic Red", "color_hex": "FF0000", "density": 1.24, "diameter": 1.75,
     "weight": 1000, "spool_weight": 250, "extruder_temp": 210, "bed_temp": 55},
    {"id": "bambu-pla-basic-blue", "manufacturer": "Bambu Lab", "material": "PLA",
     "name": "Basic Blue", "color_hex": "0000FF", "density": 1.24, "diameter": 1.75,
     "weight": 1000, "spool_weight": 250, "extruder_temp": 210, "bed_temp": 55},
    {"id": "poly-pla-dual", "manufacturer": "Polymaker", "material": "PLA",
     "name": "PolyTerra Dual", "color_hex": "112233", "color_hexes": ["112233", "445566"],
     "multi_color_direction": "coaxial", "line": "PolyTerra", "density": 1.27,
     "diameter": 1.75, "weight": 1000, "spool_weight": 0},
    {"id": "poly-petg-black", "manufacturer": "Polymaker", "material": "PETG",
     "name": "PolyLite Black", "color_hex": "000000", "density": 1.25,
     "diameter": 1.75, "weight": 1000, "spool_weight": 140},
    {"id": "skip-no-color", "manufacturer": "Polymaker", "material": "ABS",
     "name": "No Color", "density": 1.05, "diameter": 1.75, "weight": 1000},
    {"id": "skip-other-diameter", "manufacturer": "Polymaker", "material": "PLA",
     "name": "Wide", "color_hex": "ABCDEF", "density": 1.24, "diameter": 2.85},
]

node_script = r'''
const fs = require('fs');
const cb = require(process.argv[2]);
const list = JSON.parse(fs.readFileSync(process.argv[3], 'utf8'));
const r = cb.buildFromFilaments(list, 1700000000);
fs.writeFileSync(process.argv[4], Buffer.from(r.bytes));
console.log(JSON.stringify({entries: r.entries, pairs: r.pairs, crc: r.crc}));
'''

cpp = r'''
#include "services/local_catalog.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static unsigned char* g_data = nullptr;
static uint32_t g_size = 0;

static bool ramRead(void*, uint32_t off, uint8_t* buf, uint32_t len) {
  if (off > g_size || len > g_size - off) return false;
  memcpy(buf, g_data + off, len);
  return true;
}

int main(int argc, char** argv) {
  if (argc < 3) return 2;
  FILE* f = fopen(argv[2], "rb");
  if (!f) return 3;
  fseek(f, 0, SEEK_END);
  g_size = (uint32_t)ftell(f);
  fseek(f, 0, SEEK_SET);
  g_data = (unsigned char*)malloc(g_size);
  if (!g_data || fread(g_data, 1, g_size, f) != g_size) return 3;
  fclose(f);
  LsCatalogIo io = { nullptr, ramRead, g_size };
  static char out[512 * 1024];
  int st;
  if (strcmp(argv[1], "index") == 0) {
    st = lsCatalogIndexJson(io, out, sizeof(out));
  } else if (strcmp(argv[1], "indexstream") == 0) {
    static char work[512];
    LsCatalogIndexStream* ss = nullptr;
    LsCatalogIndexBegin beg = { &io, work, sizeof(work) };
    if (!lsCatalogIndexBegin(beg, &ss)) return 1;
    size_t p = 0;
    for (;;) {
      const char* d = nullptr; size_t l = 0;
      const int r = lsCatalogIndexStep(ss, &d, &l);
      if (r == 1) break;
      if (r != 0) return 1;
      if (p + l < sizeof(out)) { memcpy(out + p, d, l); p += l; }
    }
    lsCatalogIndexEnd(ss);
    out[p] = '\0';
    puts(out);
    return 0;
  } else if (strcmp(argv[1], "list") == 0 && argc >= 5) {
    st = lsCatalogListJson(io, argv[3], argv[4], out, sizeof(out));
  } else if (strcmp(argv[1], "stream") == 0 && argc >= 5) {
    static char work[512];
    LsCatalogListStream* ss = nullptr;
    LsCatalogListBegin beg = { &io, argv[3], argv[4], work, sizeof(work) };
    if (!lsCatalogListBegin(beg, &ss)) return 1;
    size_t p = 0;
    for (;;) {
      const char* d = nullptr; size_t l = 0;
      const int r = lsCatalogListStep(ss, &d, &l);
      if (r == 1) break;
      if (r != 0) return 1;
      if (p + l < sizeof(out)) { memcpy(out + p, d, l); p += l; }
    }
    lsCatalogListEnd(ss);
    out[p] = '\0';
    puts(out);
    return 0;
  } else if (strcmp(argv[1], "bad") == 0) {
    g_data[0] ^= 0xFF;
    st = lsCatalogIndexJson(io, out, sizeof(out));
  } else {
    return 2;
  }
  if (st != 200) { printf("status=%d\n", st); return 1; }
  puts(out);
  return 0;
}
'''

embedded = embedded_h.read_text()
assert "R\"CATJS(\n" in embedded and ")CATJS\";" in embedded
inner = embedded.split("R\"CATJS(\n", 1)[1].rsplit(")CATJS\";", 1)[0]
if inner != builder_js.read_text():
    print("src/web/catalog_builder_js.h is out of date with tools/catalog_builder.js", file=sys.stderr)
    sys.exit(1)

with tempfile.TemporaryDirectory() as tmp:
    t = Path(tmp)
    (t / "fixture.json").write_text(json.dumps(fixture))
    (t / "build.js").write_text(node_script)
    catalog = t / "catalog.bin"
    r = subprocess.run(["node", str(t / "build.js"), str(builder_js),
                        str(t / "fixture.json"), str(catalog)],
                       check=True, capture_output=True, text=True)
    summary = json.loads(r.stdout)
    assert summary == {"entries": 4, "pairs": 3, "crc": summary["crc"]}, summary
    assert catalog.stat().st_size == 2 * 1024 * 1024

    cpp_file = t / "t.cpp"
    binary = t / "t"
    cpp_file.write_text(cpp)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "src"),
                    str(cpp_file), str(root / "src/services/local_catalog.cpp"),
                    str(root / "src/services/local_spoolman_json.cpp"),
                    str(root / "src/services/local_store_format.cpp"),
                    str(root / "src/services/material_family.cpp"),
                    "-o", str(binary)], check=True)

    out = subprocess.run([str(binary), "index", str(catalog)], check=True,
                         capture_output=True, text=True).stdout
    index = json.loads(out)
    by_maker = {m["name"]: m for m in index}
    assert set(by_maker) == {"Bambu Lab", "Polymaker"}, index
    assert by_maker["Bambu Lab"]["count"] == 2
    assert by_maker["Bambu Lab"]["materials"] == [{"name": "PLA", "count": 2}]
    assert by_maker["Polymaker"]["count"] == 2
    mats = {m["name"]: m["count"] for m in by_maker["Polymaker"]["materials"]}
    assert mats == {"PETG": 1, "PLA": 1}, mats

    out = subprocess.run([str(binary), "indexstream", str(catalog)], check=True,
                         capture_output=True, text=True).stdout
    assert json.loads(out) == index, "index stream differs from buffered index"

    out = subprocess.run([str(binary), "list", str(catalog), "Polymaker", "PLA"],
                         check=True, capture_output=True, text=True).stdout
    entries = json.loads(out)
    assert len(entries) == 1, entries
    e = entries[0]
    assert e["id"] == "poly-pla-dual" and e["name"] == "PolyTerra Dual"
    assert e["line"] == "PolyTerra" and e["color_hex"] == "112233"
    assert e["color_hexes"] == ["112233", "445566"]
    assert e["multi_color_direction"] == "coaxial"
    assert abs(e["density"] - 1.27) < 1e-4 and e["weight"] == 1000

    out = subprocess.run([str(binary), "stream", str(catalog), "Polymaker", "PLA"],
                         check=True, capture_output=True, text=True).stdout
    assert json.loads(out) == entries, "stream output differs from list"

    out = subprocess.run([str(binary), "list", str(catalog), "bambu lab", "pla"],
                         check=True, capture_output=True, text=True).stdout
    names = [x["name"] for x in json.loads(out)]
    assert names == ["Basic Blue", "Basic Red"], names
    e = json.loads(out)[1]
    assert e["extruder_temp"] == 210 and e["bed_temp"] == 55 and e["spool_weight"] == 250

    out = subprocess.run([str(binary), "list", str(catalog), "Nobody", "PLA"],
                         check=True, capture_output=True, text=True).stdout
    assert json.loads(out) == []

    bad = subprocess.run([str(binary), "bad", str(catalog)], capture_output=True, text=True)
    assert bad.returncode == 1 and "status=422" in bad.stdout, bad.stdout

print("local catalog: ok")
