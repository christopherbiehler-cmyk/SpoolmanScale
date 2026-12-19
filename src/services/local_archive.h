#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_export.h"
#include "services/local_storage.h"

// Archive operations of the local inventory (P5, N-13): archiving moves a
// spool into the archive file and index (2000 slots), restoring brings it
// back, and deleting removes it from the archive. Runs on the loop task with
// the storage lock held by the caller (or not, as noted).
// op: 1 archive, 2 restore, 3 delete archived. Writes a JSON answer into out
// and returns the HTTP status.
bool lsBodyArchived(const uint8_t* body, size_t len, bool* want);
// True when the PATCH body carries fields besides archived and rev_seq.
bool lsBodyHasOtherFields(const uint8_t* body, size_t len);
// True when the JSON object carries a top-level key not in allowed (W6/W7).
bool lsBodyUnknownField(const uint8_t* body, size_t len, const char* const* allowed,
                        size_t count, char* out);
// Reads rev_seq from a PATCH body (N-10 conflict protection).
bool lsBodyRevSeqValue(const uint8_t* body, size_t len, uint32_t* out);
// Copies body without the rev_seq member; returns 0 when it is absent.
size_t lsStripRevSeq(const uint8_t* body, size_t len, char* out, size_t n);
// Copies body without the archived member; returns the length (0 when absent).
size_t lsStripArchived(const uint8_t* body, size_t len, char* out, size_t n);
// Stores a consumer ack as an LS_ENTRY_ACK journal entry (caller holds the lock).
bool lsArchiveSetAck(LsStorage* dev, uint32_t seq, const char* name);
int lsArchiveOp(LsStorage* dev, uint32_t id, uint8_t op, char* out, size_t n);
// Export callback: comma separated archived spool objects.
bool lsArchiveExportJson(void* dev, LsExportSink sink, void* sink_ctx);
// After loading: resolves duplicates between active store and archive after a
// power cut (active with newer rev_seq wins, else archive wins). True when
// the store changed and a fresh stand should be written.
bool lsArchiveReconcile(LsStorage* dev);
bool lsArchiveTestCorruptStands(LsStorage* dev);
