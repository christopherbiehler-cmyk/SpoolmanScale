#include "services/local_backup_rules.h"

// Below this the clock is not set (no NTP yet): no date, no reminder.
#define LB_MIN_VALID_EPOCH  1000000000u
#define LB_REMIND_DAYS      30u
#define LB_REMIND_SECONDS   (LB_REMIND_DAYS * 86400u)

bool localBackupRemindDue(uint32_t now, uint32_t created, uint32_t last_backup,
                          uint32_t last_remind) {
  if (now < LB_MIN_VALID_EPOCH) return false;
  const uint32_t base = last_backup ? last_backup : created;
  if (base == 0 || now < base) return false;
  if (now - base < LB_REMIND_SECONDS) return false;
  if (last_remind != 0 && now >= last_remind && now - last_remind < LB_REMIND_SECONDS) return false;
  return true;
}
