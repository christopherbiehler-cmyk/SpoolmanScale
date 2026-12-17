#include "services/local_catalog.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "services/local_spoolman_json.h"
#include "services/local_store_internal.h"

// ------------------------------------------------------------
//  Little-endian helpers and header
// ------------------------------------------------------------

static uint32_t rdU32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int16_t rdI16(const uint8_t* p) {
  return (int16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static float rdF32(const uint8_t* p) {
  float f = 0.0f;
  memcpy(&f, p, 4);
  return f;
}

bool lsCatalogParseHeader(const uint8_t hdr[LS_CATALOG_HEADER_BYTES], LsCatalogHdr* out) {
  if (!hdr || !out) return false;
  if (memcmp(hdr, LS_CATALOG_MAGIC, 7) != 0 || hdr[7] != 0) return false;
  if (hdr[8] != LS_CATALOG_VERSION || hdr[9] != LS_CATALOG_HEADER_BYTES) return false;
  if (rdU32(hdr + 36) != lsCrc32(hdr, 36)) return false;
  LsCatalogHdr h = {};
  h.version = hdr[8];
  h.pair_count = rdU32(hdr + 12);
  h.entry_count = rdU32(hdr + 16);
  h.entries_offset = rdU32(hdr + 20);
  h.data_bytes = rdU32(hdr + 24);
  h.payload_crc = rdU32(hdr + 28);
  h.build_time = rdU32(hdr + 32);
  if (h.pair_count > LS_CATALOG_MAX_PAIRS) return false;
  if (h.entries_offset != LS_CATALOG_HEADER_BYTES + h.pair_count * LS_CATALOG_PAIR_BYTES) return false;
  if (h.data_bytes < h.entries_offset) return false;
  *out = h;
  return true;
}

// ------------------------------------------------------------
//  Buffered sequential reader over the I/O callback
// ------------------------------------------------------------

#define CAT_BUF_BYTES 1024u

struct CatReader {
  const LsCatalogIo* io;
  uint32_t pos;
  uint32_t end;      // exclusive upper bound
  uint8_t buf[CAT_BUF_BYTES];
  uint32_t len;
  uint32_t idx;
};

static void catReaderInit(CatReader* r, const LsCatalogIo* io, uint32_t start, uint32_t end) {
  r->io = io;
  r->pos = start;
  r->end = end;
  r->len = 0;
  r->idx = 0;
}

static bool catRead(CatReader* r, uint8_t* dst, uint32_t n) {
  while (n > 0) {
    if (r->idx >= r->len) {
      if (r->pos >= r->end) return false;
      uint32_t want = CAT_BUF_BYTES;
      if (want > r->end - r->pos) want = r->end - r->pos;
      if (!r->io->read(r->io->ctx, r->pos, r->buf, want)) return false;
      r->pos += want;
      r->len = want;
      r->idx = 0;
    }
    uint32_t take = r->len - r->idx;
    if (take > n) take = n;
    if (dst) { memcpy(dst, r->buf + r->idx, take); dst += take; }
    r->idx += take;
    n -= take;
  }
  return true;
}

static bool catReadHeader(const LsCatalogIo& io, LsCatalogHdr* h) {
  if (!io.read || io.size < LS_CATALOG_HEADER_BYTES) return false;
  uint8_t hdr[LS_CATALOG_HEADER_BYTES];
  if (!io.read(io.ctx, 0, hdr, sizeof(hdr))) return false;
  return lsCatalogParseHeader(hdr, h);
}

static size_t boundedLen(const char* s, size_t max) {
  size_t n = 0;
  while (n < max && s[n]) n++;
  return n;
}

// ------------------------------------------------------------
//  Index: makers with their materials and counts
// ------------------------------------------------------------

static void emitMakerOpen(Jw* w, bool* first_maker) {
  if (!*first_maker) jwCh(w, ',');
  *first_maker = false;
  jwCh(w, '{');
  jwStr(w, "materials");
  jwCh(w, ':');
  jwCh(w, '[');
}

static void emitMakerClose(Jw* w, const char* maker, uint32_t total) {
  jwCh(w, ']');
  jwCh(w, ',');
  jwStr(w, "count"); jwCh(w, ':'); jwU(w, total); jwCh(w, ',');
  jwStr(w, "name"); jwCh(w, ':'); jwStr(w, maker);
  jwCh(w, '}');
}

int lsCatalogIndexJson(const LsCatalogIo& io, char* out, size_t out_size) {
  if (!io.read || io.size < LS_CATALOG_HEADER_BYTES) return 404;
  LsCatalogHdr h;
  if (!catReadHeader(io, &h)) return 422;
  Jw w;
  jwInit(&w, out, out_size);
  CatReader r;
  catReaderInit(&r, &io, LS_CATALOG_HEADER_BYTES, h.entries_offset);
  jwCh(&w, '[');
  bool first_maker = true;
  bool first_mat = true;
  char cur[32] = "";
  uint32_t maker_total = 0;
  for (uint32_t i = 0; i < h.pair_count; i++) {
    uint8_t rec[LS_CATALOG_PAIR_BYTES];
    if (!catRead(&r, rec, sizeof(rec))) return 500;
    char maker[32], material[17];
    const size_t mn = boundedLen((const char*)rec, LS_CATALOG_MAKER_MAX);
    memcpy(maker, rec, mn); maker[mn] = '\0';
    const size_t matn = boundedLen((const char*)rec + 32, LS_CATALOG_MATERIAL_MAX);
    memcpy(material, rec + 32, matn); material[matn] = '\0';
    const uint32_t count = rdU32(rec + 52);
    if (cur[0] == '\0' || strcasecmp(cur, maker) != 0) {
      if (cur[0] != '\0') emitMakerClose(&w, cur, maker_total);
      emitMakerOpen(&w, &first_maker);
      snprintf(cur, sizeof(cur), "%s", maker);
      maker_total = 0;
      first_mat = true;
    }
    if (!w.ok) return 500;
    if (!first_mat) jwCh(&w, ',');
    first_mat = false;
    jwCh(&w, '{');
    jwStr(&w, "name"); jwCh(&w, ':'); jwStr(&w, material); jwCh(&w, ',');
    jwStr(&w, "count"); jwCh(&w, ':'); jwU(&w, count);
    jwCh(&w, '}');
    maker_total += count;
  }
  if (cur[0] != '\0') emitMakerClose(&w, cur, maker_total);
  jwCh(&w, ']');
  return w.ok ? 200 : 500;
}

// ------------------------------------------------------------
//  Entries of one maker and material
// ------------------------------------------------------------

#define CAT_ENTRY_MAX_BYTES 400u

static bool emitEntry(Jw* w, const uint8_t* len8, const uint8_t* body) {
  static const char* const STR_KEYS[8] = {
    "id", "manufacturer", "material", "name", "line", "color_hex",
    nullptr, nullptr
  };
  // String order: id, manufacturer, material, name, line, color_hex,
  // color_hexes (comma list), multi_color_direction.
  unsigned total = 0;
  for (int i = 0; i < 8; i++) total += len8[i];
  const uint8_t* p = body;
  const uint8_t* end = body + total + 20;
  char vals[8][96];
  const unsigned caps[8] = { 80, 32, 17, 96, 25, 9, 64, 16 };
  for (int i = 0; i < 8; i++) {
    unsigned n = len8[i];
    if (n >= caps[i]) n = caps[i] - 1;
    memcpy(vals[i], p, n);
    vals[i][n] = '\0';
    p += len8[i];
  }
  if (p + 20 > end) return false;
  const float density = rdF32(p);
  const float diameter = rdF32(p + 4);
  const float weight = rdF32(p + 8);
  const float spool_weight = rdF32(p + 12);
  const int16_t extruder = rdI16(p + 16);
  const int16_t bed = rdI16(p + 18);
  jwCh(w, '{');
  for (int i = 0; i < 6; i++) {
    if ((i == 4 && !vals[4][0])) continue;   // line optional
    jwStr(w, STR_KEYS[i]); jwCh(w, ':'); jwStr(w, vals[i]); jwCh(w, ',');
  }
  if (vals[6][0]) {
    jwStr(w, "color_hexes"); jwCh(w, ':'); jwCh(w, '[');
    bool first = true;
    const char* s = vals[6];
    while (*s) {
      const char* c = strchr(s, ',');
      const size_t n = c ? (size_t)(c - s) : strlen(s);
      if (n) {
        if (!first) jwCh(w, ',');
        first = false;
        jwCh(w, '"');
        for (size_t i = 0; i < n; i++) jwCh(w, s[i]);
        jwCh(w, '"');
      }
      if (!c) break;
      s = c + 1;
    }
    jwCh(w, ']'); jwCh(w, ',');
    if (vals[7][0]) {
      jwStr(w, "multi_color_direction"); jwCh(w, ':'); jwStr(w, vals[7]); jwCh(w, ',');
    }
  }
  jwStr(w, "diameter"); jwCh(w, ':'); jwF(w, diameter > 0.0f ? diameter : 1.75f);
  if (density > 0.0f) { jwCh(w, ','); jwStr(w, "density"); jwCh(w, ':'); jwF(w, density); }
  if (weight > 0.0f) { jwCh(w, ','); jwStr(w, "weight"); jwCh(w, ':'); jwF(w, weight); }
  if (spool_weight > 0.0f) {
    jwCh(w, ','); jwStr(w, "spool_weight"); jwCh(w, ':'); jwF(w, spool_weight);
  }
  if (extruder != 0) {
    jwCh(w, ','); jwStr(w, "extruder_temp"); jwCh(w, ':'); jwI(w, extruder);
  }
  if (bed != 0) {
    jwCh(w, ','); jwStr(w, "bed_temp"); jwCh(w, ':'); jwI(w, bed);
  }
  jwCh(w, '}');
  return true;
}

int lsCatalogListJson(const LsCatalogIo& io, const char* maker, const char* material,
                      char* out, size_t out_size) {
  if (!io.read || io.size < LS_CATALOG_HEADER_BYTES) return 404;
  if (!maker) maker = "";
  if (!material) material = "";
  LsCatalogHdr h;
  if (!catReadHeader(io, &h)) return 422;
  Jw w;
  jwInit(&w, out, out_size);
  jwCh(&w, '[');
  bool first = true;
  CatReader pr;
  catReaderInit(&pr, &io, LS_CATALOG_HEADER_BYTES, h.entries_offset);
  for (uint32_t i = 0; i < h.pair_count; i++) {
    uint8_t rec[LS_CATALOG_PAIR_BYTES];
    if (!catRead(&pr, rec, sizeof(rec))) return 500;
    char m[32], mat[17];
    const size_t mn = boundedLen((const char*)rec, LS_CATALOG_MAKER_MAX);
    memcpy(m, rec, mn); m[mn] = '\0';
    const size_t matn = boundedLen((const char*)rec + 32, LS_CATALOG_MATERIAL_MAX);
    memcpy(mat, rec + 32, matn); mat[matn] = '\0';
    if (strcasecmp(m, maker) != 0 || strcasecmp(mat, material) != 0) continue;
    const uint32_t off = rdU32(rec + 56);
    const uint32_t bytes = rdU32(rec + 60);
    if (off < h.entries_offset || off > h.data_bytes || bytes > h.data_bytes - off) return 422;
    CatReader er;
    catReaderInit(&er, &io, off, off + bytes);
    uint32_t left = bytes;
    while (left > 0) {
      uint8_t len8[8];
      if (left < 8 || !catRead(&er, len8, 8)) return 500;
      left -= 8;
      unsigned str_total = 0;
      for (int k = 0; k < 8; k++) str_total += len8[k];
      if (str_total + 20 > CAT_ENTRY_MAX_BYTES || str_total + 20 > left) return 422;
      uint8_t body[CAT_ENTRY_MAX_BYTES];
      if (!catRead(&er, body, str_total + 20)) return 500;
      left -= str_total + 20;
      if (w.pos + 600 >= w.cap) return 500;
      if (!first) jwCh(&w, ',');
      first = false;
      if (!emitEntry(&w, len8, body)) return 422;
      if (!w.ok) return 500;
    }
  }
  jwCh(&w, ']');
  return w.ok ? 200 : 500;
}

// ------------------------------------------------------------
//  Streaming variant (N-13): the list piece by piece.
// ------------------------------------------------------------

struct LsCatalogListStream {
  const LsCatalogIo* io;
  char maker[32];
  char material[17];
  LsCatalogHdr h;
  CatReader pr, er;
  uint32_t pair_i;
  uint32_t entries_left;
  bool first;
  uint8_t phase;   // 0 "[", 1 pairs, 2 entries, 3 done
  char* buf;
  size_t buf_size;
};

bool lsCatalogListBegin(const LsCatalogListBegin& in, LsCatalogListStream** out) {
  const LsCatalogIo& io = *in.io;
  const char* maker = in.maker;
  const char* material = in.material;
  char* buf = in.buf;
  const size_t buf_size = in.buf_size;
  if (!io.read || io.size < LS_CATALOG_HEADER_BYTES || !out || !buf || buf_size < 512) return false;
  LsCatalogHdr h;
  if (!catReadHeader(io, &h)) return false;
  LsCatalogListStream* s = (LsCatalogListStream*)malloc(sizeof(LsCatalogListStream));
  if (!s) return false;
  memset(s, 0, sizeof(*s));
  s->io = &io;
  snprintf(s->maker, sizeof(s->maker), "%s", maker ? maker : "");
  snprintf(s->material, sizeof(s->material), "%s", material ? material : "");
  s->h = h;
  s->buf = buf;
  s->buf_size = buf_size;
  catReaderInit(&s->pr, &io, LS_CATALOG_HEADER_BYTES, h.entries_offset);
  s->phase = 0;
  s->first = true;
  *out = s;
  return true;
}

int lsCatalogListStep(LsCatalogListStream* s, const char** data, size_t* len) {
  if (!s) return 1;
  if (s->phase == 0) {
    s->phase = 1;
    *data = "[";
    *len = 1;
    return 0;
  }
  if (s->phase == 1) {
    // find the next matching pair
    for (; s->pair_i < s->h.pair_count; s->pair_i++) {
      uint8_t rec[LS_CATALOG_PAIR_BYTES];
      if (!catRead(&s->pr, rec, sizeof(rec))) return 3;
      char m[32], mat[17];
      const size_t mn = boundedLen((const char*)rec, LS_CATALOG_MAKER_MAX);
      memcpy(m, rec, mn); m[mn] = '\0';
      const size_t matn = boundedLen((const char*)rec + 32, LS_CATALOG_MATERIAL_MAX);
      memcpy(mat, rec + 32, matn); mat[matn] = '\0';
      if (strcasecmp(m, s->maker) != 0 || strcasecmp(mat, s->material) != 0) continue;
      const uint32_t off = rdU32(rec + 56);
      const uint32_t bytes = rdU32(rec + 60);
      if (off < s->h.entries_offset || off > s->h.data_bytes || bytes > s->h.data_bytes - off) return 2;
      catReaderInit(&s->er, s->io, off, off + bytes);
      s->entries_left = bytes;
      s->phase = 2;
      s->pair_i++;
      break;
    }
    if (s->phase != 2) { s->phase = 3; *data = "]"; *len = 1; return 0; }
  }
  if (s->phase == 2) {
    while (s->entries_left > 0) {
      uint8_t len8[8];
      if (s->entries_left < 8 || !catRead(&s->er, len8, 8)) return 3;
      s->entries_left -= 8;
      unsigned str_total = 0;
      for (int k = 0; k < 8; k++) str_total += len8[k];
      if (str_total + 20 > CAT_ENTRY_MAX_BYTES || str_total + 20 > s->entries_left) return 2;
      uint8_t body[CAT_ENTRY_MAX_BYTES];
      if (!catRead(&s->er, body, str_total + 20)) return 3;
      s->entries_left -= str_total + 20;
      Jw w;
      jwInit(&w, s->buf, s->buf_size);
      if (!s->first) jwCh(&w, ',');
      s->first = false;
      if (!emitEntry(&w, len8, body)) return 2;
      if (!w.ok) return 3;
      *data = s->buf;
      *len = w.pos;
      return 0;
    }
    s->phase = 1;
    return lsCatalogListStep(s, data, len);
  }
  if (s->phase == 3) return 1;
  return 1;
}

void lsCatalogListEnd(LsCatalogListStream* s) { free(s); }

// ------------------------------------------------------------
//  Streaming maker/material index (N-13): one pair per step.
// ------------------------------------------------------------

struct LsCatalogIndexStream {
  const LsCatalogIo* io;
  LsCatalogHdr h;
  CatReader r;
  uint32_t pair_i;
  char cur[32];
  uint32_t maker_total;
  bool first_maker, first_mat;
  uint8_t phase;  // 0 "[", 1 pairs, 2 done
  char* buf;
  size_t buf_size;
};

bool lsCatalogIndexBegin(const LsCatalogIndexBegin& in, LsCatalogIndexStream** out) {
  if (!in.io || !in.io->read || in.io->size < LS_CATALOG_HEADER_BYTES ||
      !out || !in.buf || in.buf_size < 512) return false;
  LsCatalogHdr h;
  if (!catReadHeader(*in.io, &h)) return false;
  LsCatalogIndexStream* s = (LsCatalogIndexStream*)malloc(sizeof(LsCatalogIndexStream));
  if (!s) return false;
  memset(s, 0, sizeof(*s));
  s->io = in.io;
  s->h = h;
  catReaderInit(&s->r, in.io, LS_CATALOG_HEADER_BYTES, h.entries_offset);
  s->first_maker = true;
  s->first_mat = true;
  s->buf = in.buf;
  s->buf_size = in.buf_size;
  *out = s;
  return true;
}

int lsCatalogIndexStep(LsCatalogIndexStream* s, const char** data, size_t* len) {
  if (!s) return 1;
  if (s->phase == 0) { s->phase = 1; *data = "["; *len = 1; return 0; }
  if (s->phase == 1) {
    if (s->pair_i >= s->h.pair_count) {
      s->phase = 2;
      Jw w;
      jwInit(&w, s->buf, s->buf_size);
      if (s->cur[0]) emitMakerClose(&w, s->cur, s->maker_total);
      jwCh(&w, ']');
      if (!w.ok) return 2;
      *data = s->buf;
      *len = w.pos;
      return 0;
    }
    uint8_t rec[LS_CATALOG_PAIR_BYTES];
    if (!catRead(&s->r, rec, sizeof(rec))) { s->phase = 2; return 2; }
    char maker[32], material[17];
    const size_t mn = boundedLen((const char*)rec, LS_CATALOG_MAKER_MAX);
    memcpy(maker, rec, mn); maker[mn] = '\0';
    const size_t matn = boundedLen((const char*)rec + 32, LS_CATALOG_MATERIAL_MAX);
    memcpy(material, rec + 32, matn); material[matn] = '\0';
    const uint32_t count = rdU32(rec + 52);
    s->pair_i++;
    Jw w;
    jwInit(&w, s->buf, s->buf_size);
    if (s->cur[0] == '\0' || strcasecmp(s->cur, maker) != 0) {
      if (s->cur[0]) emitMakerClose(&w, s->cur, s->maker_total);
      emitMakerOpen(&w, &s->first_maker);
      snprintf(s->cur, sizeof(s->cur), "%s", maker);
      s->maker_total = 0;
      s->first_mat = true;
    }
    if (!s->first_mat) jwCh(&w, ',');
    s->first_mat = false;
    jwCh(&w, '{');
    jwStr(&w, "name"); jwCh(&w, ':'); jwStr(&w, material); jwCh(&w, ',');
    jwStr(&w, "count"); jwCh(&w, ':'); jwU(&w, count);
    jwCh(&w, '}');
    s->maker_total += count;
    if (!w.ok) { s->phase = 2; return 2; }
    *data = s->buf;
    *len = w.pos;
    return 0;
  }
  return 1;
}

void lsCatalogIndexEnd(LsCatalogIndexStream* s) { free(s); }
