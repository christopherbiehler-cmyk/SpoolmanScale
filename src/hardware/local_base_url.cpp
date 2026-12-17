#include "hardware/local_storage_hw.h"

#include <Arduino.h>
#include <WiFi.h>
#include <stdio.h>
#include <string.h>

#include "app/app_state.h"
#include "services/prefs_store.h"

size_t localInventoryBaseUrl(char* out, size_t n) {
  if (!out || n < 8) return 0;
  out[0] = '\0';
  String b = prefsGetString("ls_base", "");
  b.trim();
  if (b.length()) {
    if (!b.startsWith("http://") && !b.startsWith("https://")) b = "http://" + b;
    while (b.length() > 8 && b.endsWith("/")) b.remove(b.length() - 1);
    if ((size_t)b.length() >= n) return 0;
    snprintf(out, n, "%s", b.c_str());
    return strlen(out);
  }
  if (!wifi_ok) return 0;
  IPAddress ip = WiFi.localIP();
  if (ip == IPAddress(0, 0, 0, 0)) return 0;
  snprintf(out, n, "http://%s", ip.toString().c_str());
  return strlen(out);
}
