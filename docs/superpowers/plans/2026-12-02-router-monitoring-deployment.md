# OpenWrt monitoring deployment plan

1. Capture current installed hashes, cron entries, service state, and redacted event counts.
2. Add an isolated regression test for `cnk-blip` log rotation, mount fallback and recovery, permissions, and slow samples; confirm it fails on the current script.
3. Make the smallest script changes needed, run the regression test, existing router test suite, shell syntax checks, and package manifest verification.
4. Upload both helper scripts to `/tmp`, check SHA-256 and syntax on OpenWrt, then back up and atomically install them. Restart only `cnk-blip`.
5. Check live heartbeat, log mode and path, `cnk-cleanup --dry-run`, `cnkrouter` health and online probe. Restore backups if checks fail.
6. Record results, commit by module, and push the branch.
