# Twill Move · NextUI / TrimUI stock

Local, independent fork of Twill Studio. The two menus share **only the fork's** data. Neither searches or migrates an earlier installation.

- NextUI: the local archive `TwillMove.pak.zip` contains `Twill Move.pak/`. For this Brick Pro, deploy and update the Pak in `Roms/TwillMoveProj (MUSIC)/` at the root of the SD card. NextUI shows it as **TwillMoveProj → Twill Move**, using the existing MUSIC category support. Replace the installed Pak there on subsequent deployments. The archive is a local package. The separate **Twill Move Live Test.pak** is not this package. Keep the bundled `twill-move-filemeta.aarch64` with the launcher; TrimUI builds of BusyBox may lack the metadata and atomic-replace commands it supplies.
- Stock menu: `TwillMove-TrimUI.zip` contains `Apps/TwillMove/`.
- Data: `/mnt/SDCARD/TwillMove/` on the mounted SD card. `projects/`, `samples/`, `renders/` and the last run's `log.txt` are outside both applications. Missing or aliased storage stops launch rather than writing elsewhere.
- Local packaging is not authorization to install, run, play audio, or distribute.

Upstream project: [Twill Studio by Liminal Kid](https://github.com/LiminalKid/TwillStudio); [upstream reference manual](https://liminalkid.github.io/TwillStudio/). The fork retains GNU GPL v3, factory-kit CC0 and third-party notices in `licenses/`.
