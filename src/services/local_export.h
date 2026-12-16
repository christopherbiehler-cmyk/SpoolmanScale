#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_store.h"

// Shared JSON export of the local inventory (API form, format 1): used by
// the web download, the daily export slots on the card and before an OTA
// update. Pure logic, no Arduino; the caller supplies a buffer and a sink.
typedef bool (*LsExportSink)(void* ctx, const char* data, size_t len);

struct LsExportOut {
  uint32_t exported_at;
  char* buf;
  size_t buf_size;
  LsExportSink sink;
  void* ctx;
  // Optional: writes comma separated history event objects (no brackets).
  bool (*history)(void* ctx, LsExportSink sink, void* sink_ctx);
  void* hist_ctx;
  // Optional: writes comma separated archive spool objects (no brackets).
  bool (*archive)(void* ctx, LsExportSink sink, void* sink_ctx);
  void* arch_ctx;
};

bool lsExportWrite(const LsStore* store, const LsExportOut& out);
