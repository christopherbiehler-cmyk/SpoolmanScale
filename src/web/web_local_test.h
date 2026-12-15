#pragma once

// Test build only (LOCAL_TEST_ROUTES): routes for the local storage layer,
// all behind GATE_MAINT. Empty in the normal firmware.
class WebServer;
void localTestRoutes(WebServer& srv);
