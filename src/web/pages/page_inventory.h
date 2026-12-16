#pragma once

#include <Arduino.h>
#include <WebServer.h>

#include "web/web_pages.h"

// The inventory page of the local profile (P5): only present while BP_LOCAL
// is active. Routes: list (streamed), edit/archive via the emulator,
// permanent delete, export, changes cursor, status.
extern const WebPage PAGE_INVENTORY;
