#pragma once

#include <stdint.h>

#include "services/local_store.h"

// Tiny JSON writer for the local Spoolman emulator (no Arduino, so the host
// tests and the CI interface test compile these files directly).

struct Jw {
  char* buf;
  size_t cap;
  size_t pos;
  bool ok;
};

void jwInit(Jw* w, char* buf, size_t cap);
void jwRaw(Jw* w, const char* s);
void jwCh(Jw* w, char c);
void jwStr(Jw* w, const char* s);
void jwU(Jw* w, uint32_t v);
void jwI(Jw* w, int32_t v);
void jwF(Jw* w, float v);
void jwDate(Jw* w, uint32_t epoch);

void jwVendor(Jw* w, const LsVendorRec& v);
void jwFilament(Jw* w, const LsFilamentRec& f, const LsVendorRec* v);
void jwSpool(Jw* w, const LsSpoolRec& s, const LsFilamentRec* f, const LsVendorRec* v,
             const char* base_url = nullptr);
