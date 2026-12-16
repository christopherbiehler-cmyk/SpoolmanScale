#pragma once

#include <stddef.h>

#include "services/local_storage.h"
#include "services/local_store.h"

// Parses and validates an export file (API form, format 1) into a new store
// that can be written as a new stand (P2 import). Validation covers format
// version, limits and required fields; on failure it writes a message naming
// the field and entry into err (LS-13) and frees the store again.
// Returns LS_OK with *out_store (allocated in PSRAM when available) or an error.
struct LsImportIn {
  const char* json;
  size_t len;
  LsStorage* dev;
  char* err;
  size_t err_size;
};
LsStatus localImportFromJson(const LsImportIn& in, LsStore** out_store);
