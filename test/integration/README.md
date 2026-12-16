# Vendored inventory contract checker

These files are copied unchanged from the SpoolmanScale Integration
repository (Part 1: Inventory, contract version 1, commit 73e8409):

- `check_inventory.py`
- `inventory_rules.py`
- `database_checks.py`
- `database_rules.py`
- `httpcheck.py`

License: MIT, see `LICENSE` (Copyright (c) 2026 Nikolai Herrmann).

`test/test_local_inventory_check.py` runs `check_inventory.py` against the
on-scale Spoolman emulator (`src/services/local_spoolman.cpp`) through a tiny
host HTTP frame, so the CI interface test needs no network or installed
Spoolman.
