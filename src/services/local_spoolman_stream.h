#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_spoolman.h"

// Streaming spool list (active; archived only when allow_archived=true, which
// the scale never asks for): begin/step/end write the JSON array in pieces so
// no big PSRAM buffer is needed (N-13). step: 0 chunk, 1 done, 2 bad arg.
struct LsSpoolmanListStream;
struct LsSpoolmanListBegin {
  const LsSpoolmanCtx* ctx;
  const char* query;
  char* buf;
  size_t buf_size;
};
bool lsSpoolmanListBegin(const LsSpoolmanListBegin& in, LsSpoolmanListStream** out);
int  lsSpoolmanListStep(LsSpoolmanListStream* s, const char** data, size_t* len);
void lsSpoolmanListEnd(LsSpoolmanListStream* s);
