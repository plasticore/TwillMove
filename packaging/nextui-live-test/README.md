# Twill Move Live Test

The isolated package layout is `Tools/tg5040/Twill Move Live Test.pak/` on NextUI. The separately named `Twill Move V1A Isolation Test.pak` is also supported; each keeps its own data folder. Neither is a default installation or the production Pak. The launcher uses the device SDL and stores its log, autosave, generated factory samples and settings in the Pak's own `data/` folder. The test build uses serial audio, leaves the device's codec compressor and power settings alone, and disables capture and hardware MIDI.

Build with `TWILL_SESSION_TEST_PAK=ON` in a separate Linux AArch64 build directory and run
`tools/make-nextui-live-test-pak.sh` with `TWILL_BIN` pointing to that directory's `twill-move`. Do not use
the normal build. This includes the small `twill-move-filemeta.aarch64` needed by older TrimUI BusyBox.

- L2/R2 change views. From Arrangement, L2 wraps straight to Session.
- On Session, L1 launches the selected cell or cancels its queued change. Start launches the row.
- R1+L1 stops the track, R1+Start stops playback, and R1+R2 launches at the next audio grid point.
- A assigns an existing clip, B+A clears the cell, X toggles a STOP cell. A plain empty cell leaves a track alone during row launch.
- Select+Start exits. Bindings are temporary. The 8-track, 8-scene grid initially references up to eight distinct existing clips per track. Unused tracks and cells stay empty.

Only if a future device-side scripted check is separately approved, pass `--session-smoke` to this launcher. It checks the Session tab, scene launch, stop, return to Arrangement and serial audio, then exits. The program writes its observations to `data/live-test.log`.
