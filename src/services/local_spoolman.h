#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_catalog.h"
#include "services/local_store.h"

// ============================================================
//  LOCAL SPOOLMAN: THE SPOOLMAN 0.27 SUBSET SERVED FROM THE LOCAL STORE
//
//  Pure logic without Arduino, so the host tests compile it and the CI
//  interface test runs check_inventory.py against it. One function answers
//  one request (method, path, query, body) with a status code and a JSON
//  body. The device glue (P3) implements the "weiche": it forwards Spoolman
//  requests addressed to the BP_LOCAL pseudo address to this function.
//
//  Writes go through ctx.commit: the caller appends the encoded journal
//  entry under its lock and applies it to the store, then the response is
//  built from the updated store. Reads never touch the card or the journal.
// ============================================================

struct LsSpoolmanCtx {
  LsStore* store;
  LsArchiveIndex* archive;
  // Returns LsStatus (0 = ok). LS_ERR_FULL maps to LS-05.
  int (*commit)(void* ctx, const uint8_t* entry, size_t len);
  void* commit_ctx;
  // The filament catalog file for /api/v1/external/... (P4). Zeroed when no
  // catalog is available: those routes then answer 404 LS-10.
  LsCatalogIo catalog;
  // Base address for the spool url field (P5 label QR links); null = none.
  const char* base_url;
  // Archive access (local profile): resolve archived spools without card I/O
  // in the worker. The device implements archive_read via the loop handshake.
  int  (*archive_find_tag)(void* ctx, const char* uid);
  int  (*archive_find_id)(void* ctx, uint32_t id);
  bool (*archive_read)(void* ctx, uint32_t slot, LsSpoolRec* sp, LsFilamentRec* fil, LsVendorRec* ven);
  // Optional card cold-data port (local profile): long fields and comments
  // live in fixed files on the card and are loaded when an entity is opened.
  void* cold_ctx;
  bool (*cold_load)(void* ctx, uint8_t type, int slot, void* rec);
  bool (*cold_save)(void* ctx, uint8_t type, int slot, const void* rec);
  const char* (*comment_get)(void* ctx, uint8_t type, int slot);
  bool (*comment_set)(void* ctx, uint8_t type, int slot, const char* text);
  const char* (*archive_comment_get)(void* ctx, uint32_t slot, uint8_t which);
};

struct LsSpoolmanReq {
  const char* method;
  const char* path;
  const char* query;  // null when there is none
  const uint8_t* body;
  size_t body_len;
};

// Handles one request. Writes the response body into out (NUL terminated,
// never more than out_size - 1 bytes) and returns the HTTP status code.
// A body that would be discarded by patchJson/postJson/putJson is still
// returned here; the side channel "last error" is filled with the LS code
// when one of those writes answered 4xx/5xx.
int lsSpoolmanHandle(const LsSpoolmanCtx& ctx, const LsSpoolmanReq& req, char* out, size_t out_size);

// Last LS error code of a failed write, for the display side channel (N-24).
void lsSpoolmanLastError(const LsSpoolmanCtx& ctx, char code[6]);
