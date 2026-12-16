#pragma once

#include <stdint.h>

// Reminder to download a backup in the browser (N-19): when the last backup
// (or, if there never was one, the inventory's creation) is 30 days or older,
// and no reminder was shown in the last 30 days. Pure arithmetic, so the host
// test pins it down. now/created/last_backup/last_remind are epoch seconds;
// 0 means unknown.
bool localBackupRemindDue(uint32_t now, uint32_t created, uint32_t last_backup,
                          uint32_t last_remind);
