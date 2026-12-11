# Mac-Screen → DJI Goggles 3 (eyepiece, 100 fps)

Streamt den Mac-Bildschirm live in die Goggles 3 (1080p bis 100 fps / 40 Mb/s,
VIDEO0-Plane via VC8000D). Gratis-Äquivalent zum kommerziellen „Sim Display" ($20).

## Voraussetzung (einmalig pro Brillen-Session)
Root-ADB + SELinux permissive über die toolya-Root-Session (die Brille fällt nach
Reboot auf Werkszustand zurück – Root ist per-session).

## REIN
    tools/eyepiece/eyepiece_start.sh          # Screen 3 (Hauptbildschirm)
    tools/eyepiece/eyepiece_start.sh "4:none" # anderer avfoundation-Screen-Index

Startet Bridge auf der Brille, schaltet die GUI transparent, streamt den Mac-Screen.

## RAUS
- Kurze **BACK-Taste** an der Brille, **oder**
- **Ctrl-C** im Terminal.
Beides beendet sauber und stellt die normale Brillen-Oberfläche wieder her.

## Qualität anpassen (ep_send.py, oben)
    W, H, FPS = 1920, 1080, 100     # Panel-Limit 1080p; FPS bis 100 (Panel = 100 Hz)
    -b:v 40M                        # Bitrate-Cap
Encoder: h264_videotoolbox (Mac-HW). AUD-Marker werden per Bitstream-Filter erzwungen.

## Dateien
- eyepiece_bridge      – Goggles-Binary (aarch64/Android, aus stv0g/natartos eyepiece, AGPL-3.0)
- ep_send.py           – Mac-Sender (ffmpeg avfoundation → H.264 → EP-Protokoll TCP 42420)
- eyepiece_start.sh    – REIN/RAUS-Wrapper mit GUI-Restore

Details & Reverse-Engineering: ../../docs/findings-2026-12-04.md
