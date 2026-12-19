#pragma once

#include <WebServer.h>
#include <stdint.h>

#include "services/local_changes.h"
#include "services/local_spoolman_json.h"
#include "services/local_store.h"

// JSON emission helpers of the local inventory page (cold fields, comments
// and tags loaded from the card).
void invSendSpoolObj(WebServer& srv, const LsStore* st, const LsSpoolRec& s, bool* first);
void invStreamSpools(WebServer& srv, const LsStore* st, bool with_archive);
bool invEmitArchivedSpool(Jw* w, uint32_t id);
void invEmitChangeData(Jw* w, const LsStore* st, const LsChange& c);
