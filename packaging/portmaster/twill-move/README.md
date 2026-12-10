# Twill Move · local PortMaster package

This private fork has its own `Twill Move.sh`, `ports/twill-move/` and `twill-move.aarch64`. Songs, autosave, renders, user samples and logs stay in the latter directory; the upstream `ports/twill/` is never a fallback. On KNULLI the optional battery-saver marker is `twill-move.pause`. This port and the fork's standalone KNULLI package are alternate launchers for the same fork slot, not separate data sets.

Build the local AArch64 `twill` CMake target (executable `twill-move`) and run `tools/make-portmaster-zip.sh` for a local archive. No PortMaster catalogue submission, update URL, installer or device test is part of this package.

Based on [upstream Twill Studio by Liminal Kid](https://github.com/LiminalKid/TwillStudio) and code from [Emilie Gillet’s eurorack](https://github.com/pichenettes/eurorack) (MIT). See `licenses/` for GPL v3, the factory-kit CC0 dedication and all third-party notices.
