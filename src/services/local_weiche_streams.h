#pragma once

// Stream wrappers over the local emulator cursors, shared by spoolman_api.cpp.
// Each pulls one list (catalog entries, catalog index, spools, filaments,
// vendors or locations) piece by piece so a large answer never needs a big
// PSRAM buffer (N-13).

#include <Arduino.h>
#include <stdlib.h>
#include <string.h>

#include "services/local_catalog.h"
#include "services/local_list_stream.h"
#include "services/local_spoolman.h"
#include "services/local_spoolman_stream.h"

// A minimal Stream over the emulator answer, so spoolmanGetStreamed() can
// feed the same body reader it feeds over HTTP.
class SpoolmanMemStream : public Stream {
 public:
  const char* data;
  size_t len;
  size_t pos;
  int available() override { return (int)(len - pos); }
  int read() override { return pos < len ? (int)(uint8_t)data[pos++] : -1; }
  int peek() override { return pos < len ? (int)(uint8_t)data[pos] : -1; }
  size_t write(uint8_t) override { return 0; }
};

// Percent-decodes the value of key in the query part of path ("" when absent).
static String queryVal(const String& path, const char* key) {
  const int q = path.indexOf('?');
  if (q < 0) return String();
  const String query = path.substring(q + 1);
  const int k = query.indexOf(String(key) + "=");
  if (k < 0) return String();
  const int v = k + (int)strlen(key) + 1;
  const int amp = query.indexOf('&', v);
  const String raw = amp < 0 ? query.substring(v) : query.substring(v, amp);
  String out;
  out.reserve(raw.length());
  for (size_t i = 0; i < raw.length(); i++) {
    const char c = raw[i];
    if (c == '%' && i + 2 < raw.length()) {
      char hx[3] = { raw[i + 1], raw[i + 2], 0 };
      out += (char)strtol(hx, nullptr, 16);
      i += 2;
    } else if (c == '+') out += ' ';
    else out += c;
  }
  return out;
}

// Pulls the catalog list piece by piece from the loop via the handshake, so a
// large maker/material list never needs the big PSRAM buffer (N-13, C-10).
class LocalCatalogStream : public Stream {
 public:
  LsCatalogListStream* st = nullptr;
  const char* chunk = nullptr;
  size_t chunk_len = 0, chunk_pos = 0;
  bool done = false;
  ~LocalCatalogStream() { if (st) lsCatalogListEnd(st); }
  bool begin(const LsCatalogIo& io, const char* maker, const char* material,
             char* buf, size_t n) {
    LsCatalogListBegin b = { &io, maker, material, buf, n };
    return lsCatalogListBegin(b, &st);
  }
  bool fill() {
    if (done || !st) return false;
    const int r = lsCatalogListStep(st, &chunk, &chunk_len);
    chunk_pos = 0;
    if (r == 1) { done = true; return false; }
    if (r != 0) { done = true; return false; }
    return true;
  }
  int available() override {
    int total = 0;
    for (;;) {
      if (chunk_pos < chunk_len) { total += (int)(chunk_len - chunk_pos); break; }
      if (!fill()) break;
    }
    return total;
  }
  int read() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos++];
  }
  int peek() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos];
  }
  size_t write(uint8_t) override { return 0; }
};

// Pulls the maker/material catalog index piece by piece (N-13).
class LocalCatalogIndexStream : public Stream {
 public:
  LsCatalogIndexStream* st = nullptr;
  const char* chunk = nullptr;
  size_t chunk_len = 0, chunk_pos = 0;
  bool done = false;
  ~LocalCatalogIndexStream() { if (st) lsCatalogIndexEnd(st); }
  bool begin(const LsCatalogIo& io, char* buf, size_t n) {
    LsCatalogIndexBegin b = { &io, buf, n };
    return lsCatalogIndexBegin(b, &st);
  }
  bool fill() {
    if (done || !st) return false;
    const int r = lsCatalogIndexStep(st, &chunk, &chunk_len);
    chunk_pos = 0;
    if (r == 1) { done = true; return false; }
    if (r != 0) { done = true; return false; }
    return true;
  }
  int available() override {
    int total = 0;
    for (;;) {
      if (chunk_pos < chunk_len) { total += (int)(chunk_len - chunk_pos); break; }
      if (!fill()) break;
    }
    return total;
  }
  int read() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos++];
  }
  int peek() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos];
  }
  size_t write(uint8_t) override { return 0; }
};

// Pulls the active spool list piece by piece from the store (N-13).
class LocalSpoolStream : public Stream {
 public:
  LsSpoolmanListStream* st = nullptr;
  const char* chunk = nullptr;
  size_t chunk_len = 0, chunk_pos = 0;
  bool done = false;
  ~LocalSpoolStream() { if (st) lsSpoolmanListEnd(st); }
  bool begin(const LsSpoolmanCtx& ctx, const char* query, char* buf, size_t n) {
    LsSpoolmanListBegin b = { &ctx, query, buf, n };
    return lsSpoolmanListBegin(b, &st);
  }
  bool fill() {
    if (done || !st) return false;
    const int r = lsSpoolmanListStep(st, &chunk, &chunk_len);
    chunk_pos = 0;
    if (r == 1) { done = true; return false; }
    if (r != 0) { done = true; return false; }
    return true;
  }
  int available() override {
    int total = 0;
    for (;;) {
      if (chunk_pos < chunk_len) { total += (int)(chunk_len - chunk_pos); break; }
      if (!fill()) break;
    }
    return total;
  }
  int read() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos++];
  }
  int peek() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos];
  }
  size_t write(uint8_t) override { return 0; }
};

// Pulls the filament, vendor or location list piece by piece from the store
// (N-13), the same way LocalSpoolStream pulls the spool list.
class LocalListStream : public Stream {
 public:
  LsListStream* st = nullptr;
  const char* chunk = nullptr;
  size_t chunk_len = 0, chunk_pos = 0;
  bool done = false;
  ~LocalListStream() { if (st) lsListEnd(st); }
  bool begin(const LsSpoolmanCtx& ctx, const char* query, LsListKind kind,
             char* buf, size_t n) {
    LsListBegin b = { &ctx, query, kind, buf, n };
    return lsListBegin(b, &st);
  }
  bool fill() {
    if (done || !st) return false;
    const int r = lsListStep(st, &chunk, &chunk_len);
    chunk_pos = 0;
    if (r == 1) { done = true; return false; }
    if (r != 0) { done = true; return false; }
    return true;
  }
  int available() override {
    int total = 0;
    for (;;) {
      if (chunk_pos < chunk_len) { total += (int)(chunk_len - chunk_pos); break; }
      if (!fill()) break;
    }
    return total;
  }
  int read() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos++];
  }
  int peek() override {
    if (chunk_pos >= chunk_len && !fill()) return -1;
    return (int)(uint8_t)chunk[chunk_pos];
  }
  size_t write(uint8_t) override { return 0; }
};
