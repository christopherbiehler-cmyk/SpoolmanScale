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

// State of activating the local inventory (P3 setup flow).
enum LocalStorageState : uint8_t {
  LS_ACT_IDLE = 0,     // not asked yet
  LS_ACT_DONE,         // loaded and ready
  LS_ACT_NO_CARD,      // LS-01: no microSD card
  LS_ACT_FOUND,        // card carries an inventory, waiting for adopt yes/no
  LS_ACT_ERROR,        // boot/setup failed (see localStorageLastBoot())
};
LocalStorageState localStorageState();
uint32_t localStorageFoundCount();
int localStorageLastBoot();
bool localStorageCardReady();
// Asks the loop to set the inventory up (new card) or load it (own card);
// when the card carries another inventory it stops at LS_ACT_FOUND.
void localStorageRequestActivate();
// Answer to LS_ACT_FOUND: true adopts the card's inventory as this scale's.
void localStorageAdopt(bool yes);
// Forgets the kept inventory id (used when the card is replaced).
void localStorageForgetId();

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
