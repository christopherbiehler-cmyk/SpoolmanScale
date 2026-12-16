#pragma once

#include <stddef.h>
#include <stdint.h>

#include "services/local_spoolman.h"
#include "services/local_storage.h"

// Device glue of the local inventory storage layer (P2): esp_partition for
// the 64 KB journal region and Arduino SD in "r+" mode for the fixed size
// files. The working structures live in PSRAM and are allocated only when
// the storage is actually set up (test build route now, profile BP_LOCAL
// with P3). The loop calls localStorageTick() once per pass.

bool localStorageReady();
void localStorageTick();
bool localStorageSleepReady();

// Appends an encoded journal entry under the lock and applies it to the
// in-memory store. Any task may call this.
LsStatus localStorageAppendEntry(const uint8_t* entry, size_t len);

// Test build routes (behind GATE_MAINT): pending flags carried out by the loop.
bool localStorageTestRequestSetup();
bool localStorageTestRequestState();
size_t localStorageTestJson(char* out, size_t n);

// The weiche (spoolman_api.cpp) asks the local store for a Spoolman request.
// Runs under the storage lock; status is written to *status.
bool localStorageHandle(const LsSpoolmanReq& req, char* out, size_t out_size, int* status);

// Active (non archived) spool count for the connection screen.
int32_t localStorageActiveSpoolCount();
// Highest active spool id, 0 for an empty inventory (list stamp witness).
int32_t localStorageWitnessSpoolId();
