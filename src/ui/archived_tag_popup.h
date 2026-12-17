#pragma once

#include <stdbool.h>

// The dialog when a scanned tag matches an archived spool: restore it at the
// current weight, or create a new spool instead. date is a DE day or "".
// Draft: screen pending approval (niko_fragen.md F3).
void showArchivedTagDialog(const char* uid, bool is_bambu, const char* date);
// Closes it, e.g. when the spool leaves the reader.
void closeArchivedTagDialog();
