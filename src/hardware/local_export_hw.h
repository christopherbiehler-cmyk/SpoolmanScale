#pragma once

// Internal loop hooks for export slots and OTA preparation (kept out of
// local_storage_hw.cpp to keep that file focused).
void localStorageMaybeDailyExport(bool calm);
void localStorageOtaPrepTick();
