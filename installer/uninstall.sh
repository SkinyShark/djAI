#!/usr/bin/env bash
# AnalG3N — Uninstall / Reinstall / Emergency Backup Restore
# https://codeberg.org/yi5/AnalG3N (based on OpenDJI)
# Without arguments: opens interactive menu ([1] Uninstall, [2] Reinstall/Repair, [3] Backup-Restore, [4] Status).
# With explicit flags (e.g. --yes, --dry-run, --reinstall, --restore-backup): forwards cleanly.
cd "$(dirname "$0")"
if [ $# -eq 0 ]; then
    exec ./install.sh --menu
fi
for arg in "$@"; do
    case "$arg" in
        --menu|--uninstall|--reinstall|--restore-backup|--status)
            exec ./install.sh "$@"
            ;;
    esac
done
exec ./install.sh --uninstall "$@"
