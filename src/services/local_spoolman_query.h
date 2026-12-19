#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_spoolman.h"

// Helpers shared between the emulator (local_spoolman.cpp) and the streaming
// spool list (local_spoolman_stream.cpp). Implementations live in
// local_spoolman.cpp, next to the query/body helpers they build on.
bool lsQueryAllowArchived(const char* query);
bool lsQueryCopy(const char* query, const char* key, char* out, size_t n);
bool lsQueryExact(const char* query, const char* key, char* out, size_t n);
bool lsSpoolHasTag(const LsStore* store, const LsSpoolRec& s, const char* uid);
void lsLookupFilamentVendor(const LsStore* s, uint32_t filament_id,
                            LsFilamentRec* f, LsVendorRec* v);
struct LsFilVendor {
  LsFilamentRec f;
  LsVendorRec v;
  int fslot;
  int vslot;
};
void lsLoadFilVendor(const LsSpoolmanCtx& ctx, const LsStore* store, uint32_t filament_id,
                     LsFilVendor& out);
void lsSpoolColdLoad(const LsSpoolmanCtx& ctx, const LsStore* store, int slot, LsSpoolRec& s);
void lsFilamentColdLoad(const LsSpoolmanCtx& ctx, const LsStore* store, int slot, LsFilamentRec& f);
void lsVendorColdLoad(const LsSpoolmanCtx& ctx, const LsStore* store, int slot, LsVendorRec& v);
void lsColdLoadRec(const LsSpoolmanCtx& ctx, uint8_t type, int slot, void* rec);
const char* lsCommentOf(const LsSpoolmanCtx& ctx, uint8_t type, int slot);
