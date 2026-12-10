# Twill Move · local sndstation package

The Debian package `twill-move` uses `/usr/lib/twill-move/` and the launcher entry `/usr/share/sndstation/apps/twill-move.json`. Default projects, samples, renders, `log.txt` and `sdk-log.txt` stay under `$HOME/TwillMove/`; an explicitly supplied absolute `TWILL_DATA_DIR` is validated by the runtime, with diagnostics remaining on stderr/stdout. A missing HOME has no CWD fallback.

The SDK handles the device's configured sound and MIDI. Packaging is offline when a compatible prebuilt binary and the SDK licence files already exist; it does not install the package. Handheld execution is unverified.

Based on upstream [Twill Studio by Liminal Kid](https://github.com/LiminalKid/TwillStudio). GPL v3; factory kit CC0; third-party notices in `licenses/`.
