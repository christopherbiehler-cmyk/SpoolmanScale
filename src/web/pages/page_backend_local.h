#pragma once

#include <Arduino.h>
#include <WebServer.h>

// The "Ohne Server" row of the backend page and the local inventory setup
// routes (activate, adopt, status).
String backendLocalRow();
String backendLocalScript();
void backendLocalRoutes(WebServer &srv);
