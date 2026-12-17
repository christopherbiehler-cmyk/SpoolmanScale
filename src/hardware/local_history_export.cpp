#include "hardware/local_storage_hw.h"

#include <stdio.h>

#include "services/local_export.h"

bool localExportHistory(void* ctx, LsExportSink sink, void* sink_ctx) {
  (void)ctx;
  const uint32_t total = localInventoryHistoryUsed() / LS_HISTORY_EVENT_BYTES;
  // Keep the export slot from overflowing: at most the newest 2000 events.
  const uint32_t start = total > 2000u ? total - 2000u : 0;
  bool first = true;
  char item[288];
  for (uint32_t i = start; i < total; i++) {
    LsHistoryEvent e;
    if (!localInventoryHistoryRead(i, &e)) continue;
    const int n = snprintf(item, sizeof(item),
        "%s{\"seq\":%u,\"time\":%u,\"key\":\"%s\",\"source\":%u,"
        "\"kind\":\"%s\",\"field_id\":%u,\"before\":%.2f,\"after\":%.2f}",
        first ? "" : ",", (unsigned)e.seq, (unsigned)e.time, e.ss_key,
        (unsigned)e.source, e.kind == LS_HIST_WEIGH ? "weigh" : "change",
        (unsigned)e.field_id, (double)e.before, (double)e.after);
    if (n <= 0 || (size_t)n >= sizeof(item)) continue;
    if (!sink(sink_ctx, item, (size_t)n)) return false;
    first = false;
  }
  return true;
}
