#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_store.h"

// Helpers shared between the emulator (local_spoolman.cpp) and the streaming
// spool list (local_spoolman_stream.cpp). Implementations live in
// local_spoolman.cpp, next to the query/body helpers they build on.
bool lsQueryAllowArchived(const char* query);
bool lsQueryCopy(const char* query, const char* key, char* out, size_t n);
bool lsQueryExact(const char* query, const char* key, char* out, size_t n);
bool lsSpoolHasTag(const LsSpoolRec& s, const char* uid);
void lsLookupFilamentVendor(const LsStore* s, uint32_t filament_id,
                            LsFilamentRec* f, LsVendorRec* v);
