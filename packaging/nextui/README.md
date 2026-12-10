# Twill Move · NextUI / TrimUI stock

Local, independent fork of Twill Studio. The two menus share **only the fork's** data. Neither searches or migrates an earlier installation.

- NextUI: the local archive `TwillMove.pak.zip` contains `Twill Move.pak/`. Its intended parent is `Tools/tg5040/`; it is not a Pak Store update. The separate **Twill Move Live Test.pak** is not this package. Keep the bundled `twill-move-filemeta.aarch64` with the launcher; TrimUI builds of BusyBox may lack the metadata and atomic-replace commands it supplies.
- Stock menu: `TwillMove-TrimUI.zip` contains `Apps/TwillMove/`.
- Data: `/mnt/SDCARD/TwillMove/` on the mounted SD card. `projects/`, `samples/`, `renders/` and the last run's `log.txt` are outside both applications. Missing or aliased storage stops launch rather than writing elsewhere.
- Local packaging is not authorization to install, run, play audio, or distribute.

Upstream project: [Twill Studio by Liminal Kid](https://github.com/LiminalKid/TwillStudio); [upstream reference manual](https://liminalkid.github.io/TwillStudio/). The fork retains GNU GPL v3, factory-kit CC0 and third-party notices in `licenses/`.
