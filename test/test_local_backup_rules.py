"""Host test of the backup reminder rule (services/local_backup_rules.cpp)."""
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).parents[1]
source = r'''
#include "services/local_backup_rules.h"
#include <cassert>
int main() {
  const uint32_t now = 1800000000u;
  const uint32_t day = 86400u;
  // clock not set: never
  assert(!localBackupRemindDue(500000000u, 100u, 0, 0));
  // never backed up, created 29 days ago: not yet
  assert(!localBackupRemindDue(now, now - 29 * day, 0, 0));
  // created 30 days ago, never backed up: due
  assert(localBackupRemindDue(now, now - 30 * day, 0, 0));
  // backed up yesterday: not due
  assert(!localBackupRemindDue(now, now - 100 * day, now - day, 0));
  // backed up 31 days ago: due
  assert(localBackupRemindDue(now, now - 100 * day, now - 31 * day, 0));
  // reminded 10 days ago: at most once a month
  assert(!localBackupRemindDue(now, now - 100 * day, now - 31 * day, now - 10 * day));
  // reminded 31 days ago: due again
  assert(localBackupRemindDue(now, now - 100 * day, now - 31 * day, now - 31 * day));
  // unknown creation and no backup: nothing to measure
  assert(!localBackupRemindDue(now, 0, 0, 0));
  return 0;
}
'''
with tempfile.TemporaryDirectory() as tmp:
    cpp = Path(tmp) / "t.cpp"
    binary = Path(tmp) / "t"
    cpp.write_text(source)
    subprocess.run(["c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-I", str(root / "src"),
                    str(cpp), str(root / "src/services/local_backup_rules.cpp"),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print("local backup rules: ok")
