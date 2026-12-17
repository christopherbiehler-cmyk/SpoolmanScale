#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_spoolman.h"

// Streaming list cursors for the three remaining list routes: filament,
// vendor and location. One entry per step, so none of them needs a big PSRAM
// buffer (N-13). step: 0 chunk, 1 done, 2 buffer too small.
enum LsListKind : uint8_t {
  LS_LIST_FILAMENT = 1,
  LS_LIST_VENDOR = 2,
  LS_LIST_LOCATION = 3,
};

struct LsListStream;
struct LsListBegin {
  const LsSpoolmanCtx* ctx;
  const char* query;   // filter terms; null when there is none
  LsListKind kind;
  char* buf;
  size_t buf_size;
};

bool lsListBegin(const LsListBegin& in, LsListStream** out);
int  lsListStep(LsListStream* s, const char** data, size_t* len);
void lsListEnd(LsListStream* s);
