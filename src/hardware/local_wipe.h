#pragma once
// Permanently removes the local inventory files from the card and the
// inventory keys from NVS; the caller switches back to the standard profile
// and restarts. Loop task only (card access).
bool localInventoryWipeCard();
