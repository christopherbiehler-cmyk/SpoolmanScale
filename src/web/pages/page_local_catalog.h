#pragma once

#include <Arduino.h>
#include <WebServer.h>

// The filament catalog card on the backend page (local inventory active):
// age, hint after 30 days, "load catalog" button that builds the compact
// file in the browser and uploads it, and the upload/status routes.
String backendCatalogCard();
String backendCatalogScript();
void backendCatalogRoutes(WebServer &srv);
