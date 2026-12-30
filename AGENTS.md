This is a Blood package (`package.blood` + `.blood` files).
Run `blood guide` for syntax/laws, `blood guide std` for typed stdlib signatures, and `blood guide list` for all topics.
Run `scripts/build.sh` (or `BLOOD_CC=scripts/blood-clang scripts/blood.sh check && ... test`) after edits.
The native Linux host layer lives in `host/shot_host.c`; keep app-specific desktop glue there rather than changing `pkg/ui`.
Screenshots in `screenshots/` were captured from the native app running under Xephyr.
