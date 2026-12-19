#include "hardware/local_wipe.h"

#include <SD.h>
#include <stdio.h>

#include "hardware/local_storage_hw.h"
#include "hardware/sd_logger.h"
#include "services/local_storage.h"
#include "services/prefs_store.h"

static void removeIfExists(const char* path) {
  if (SD.exists(path)) SD.remove(path);
}

bool localInventoryWipeCard() {
  localStorageFileClose();
  (void)localStorageWipeJournal();
  removeIfExists(LS_PATH_STATE_A);
  removeIfExists(LS_PATH_STATE_B);
  removeIfExists(LS_PATH_ARCHIVE);
  removeIfExists(LS_PATH_ARCHIVE_INDEX);
  removeIfExists(LS_PATH_ARCHIVE_NEW);
  removeIfExists(LS_PATH_ARCHIVE_INDEX_NEW);
  removeIfExists(LS_PATH_COMMENTS);
  removeIfExists(LS_PATH_FILAMENT_COMMENTS);
  removeIfExists(LS_PATH_VENDOR_COMMENTS);
  removeIfExists(LS_PATH_VENDOR_COLD);
  removeIfExists(LS_PATH_FILAMENT_COLD);
  removeIfExists(LS_PATH_SPOOL_COLD);
  removeIfExists(LS_PATH_INFO);
  removeIfExists(LS_PATH_README);
  removeIfExists(LS_PATH_CATALOG_A);
  removeIfExists(LS_PATH_CATALOG_B);
  for (uint32_t f = 1; f <= LS_HISTORY_FILES_MAX; f++) {
    char pth[64];
    lsPathHistoryFile(f, pth, sizeof(pth));
    if (!SD.exists(pth)) break;
    SD.remove(pth);
  }
  for (uint32_t s = 1; s <= LS_EXPORT_SLOTS; s++) {
    char pth[64];
    lsPathExportSlot(s, pth, sizeof(pth));
    removeIfExists(pth);
  }
  prefsRemoveKey("ls_inv_id");
  prefsRemoveKey("ls_export_seq");
  prefsRemoveKey("ls_export_slot");
  prefsRemoveKey("ls_export_time");
  prefsRemoveKey("ls_stand_ts");
  prefsRemoveKey("ls_created");
  prefsRemoveKey("ls_backup");
  prefsRemoveKey("ls_remind");
  prefsPutUChar("backend_prof", 0);   // back to the plain Spoolman profile
  prefsFlush();
  logSD("Local inventory: wiped from card");
  return true;
}
