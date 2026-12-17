#pragma once

#include <stddef.h>
#include <stdint.h>

// ============================================================
//  LOCAL CATALOG (P4): the compact filament catalog file
//
//  Built in the browser (tools/catalog_builder.js), stored on the microSD
//  card in one of two fixed-size files, read here through a tiny I/O
//  callback (host test: RAM; device: block-by-block through the loop).
//  Pure logic, no Arduino. Format details are in tools/catalog_builder.js.
// ============================================================

#define LS_CATALOG_MAGIC       "LSCAT01"
#define LS_CATALOG_VERSION     1u
#define LS_CATALOG_HEADER_BYTES 64u
#define LS_CATALOG_PAIR_BYTES   64u
#define LS_CATALOG_MAX_PAIRS    2400u
#define LS_CATALOG_MAKER_MAX    31u
#define LS_CATALOG_MATERIAL_MAX 16u
#define LS_CATALOG_NAME_MAX     95u

struct LsCatalogHdr {
  uint8_t  version;
  uint32_t pair_count;
  uint32_t entry_count;
  uint32_t entries_offset;
  uint32_t data_bytes;
  uint32_t payload_crc;
  uint32_t build_time;
};

struct LsCatalogIo {
  void* ctx;
  bool (*read)(void* ctx, uint32_t off, uint8_t* buf, uint32_t len);
  uint32_t size;
};

// Parses and verifies the 64 byte header. False when magic, version, sizes or
// the header CRC do not match.
bool lsCatalogParseHeader(const uint8_t hdr[LS_CATALOG_HEADER_BYTES], LsCatalogHdr* out);

// Builds the index of makers and materials (light form of the inventory
// contract, GET /api/v1/external/manufacturer). Returns 200, 404 when no
// catalog io is set, 422 when the header is damaged, 500 when out is full or
// the read failed.
int lsCatalogIndexJson(const LsCatalogIo& io, char* out, size_t out_size);

// Builds the entry list for one maker and material, case-insensitive exact
// (GET /api/v1/external/filament). Diameter 1.75 mm is stored only, so the
// filter is always true. Status as above; unknown pair answers 200 with [].
int lsCatalogListJson(const LsCatalogIo& io, const char* maker, const char* material,
                      char* out, size_t out_size);

// Streaming variant of the same list, in small pieces, so a large maker/material
// list never needs a big PSRAM buffer (N-13, C-10). Begin/step/end:
//   step returns 0 with data/len, 1 when done, 2 damaged (422), 3 read error
//   (500), -1 no catalog (404). buf/buf_size is the working piece buffer.
struct LsCatalogListStream;
struct LsCatalogListBegin {
  const LsCatalogIo* io;
  const char* maker;
  const char* material;
  char* buf;
  size_t buf_size;
};
bool lsCatalogListBegin(const LsCatalogListBegin& in, LsCatalogListStream** out);
int  lsCatalogListStep(LsCatalogListStream* s, const char** data, size_t* len);
void lsCatalogListEnd(LsCatalogListStream* s);

// Streaming variant of the maker/material index, one pair per step so a large
// catalog never needs a big PSRAM buffer (N-13). step: 0 chunk, 1 done,
// 2 read error. The caller answers 404/422 from the catalog status first.
struct LsCatalogIndexStream;
struct LsCatalogIndexBegin {
  const LsCatalogIo* io;
  char* buf;
  size_t buf_size;
};
bool lsCatalogIndexBegin(const LsCatalogIndexBegin& in, LsCatalogIndexStream** out);
int  lsCatalogIndexStep(LsCatalogIndexStream* s, const char** data, size_t* len);
void lsCatalogIndexEnd(LsCatalogIndexStream* s);
