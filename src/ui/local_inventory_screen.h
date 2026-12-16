#pragma once

#include <stdint.h>

// The local inventory's setup pages on the display: the info page with the
// three limits, the waiting line, the question about an inventory found on
// the card, and a single message (no card, card not readable).
void showLocalInfoScreen();
void showLocalWaitScreen();
void showLocalFoundScreen(uint32_t count);
void showLocalMessageScreen(int text_id);
void buildLocalScreen();
