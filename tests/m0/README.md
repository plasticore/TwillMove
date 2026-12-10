# Twill Move M0 offline regression

On a native host with CMake, Ninja, a C++ compiler and SDL2 available, run from the clean M0 checkout:

```sh
tests/m0/run.sh
```

An optional argument selects a new evidence directory. With no argument the script creates a new temporary evidence directory and prints its path. It always configures a fresh Release build, builds the normal app and test targets, and only executes the test binaries. The app binary is never launched. All App fixtures use NullPlatform, with an in-memory file store, manual callback steps and a fake MIDI port.

Exit 0 means the driver found no failing subcases in the cases it executed. Exit 1 means the offline regression and trace comparison completed with failed safety subcases. Exit 2 means a build, verification or evidence step failed. Any exit requires consulting the coverage and go/no-go report for the RT items that were not observable.

The fixture uses two synthetic macro tracks at 120 BPM in 4/4. Each has one note at tick zero and a different pitch at bar two. The first two expected Note Ons are track 0/pitch 48 and track 1/pitch 60 at sample 0. The next two are track 0/pitch 50 and track 1/pitch 62 at sample 96,000. A fixed-size callback observer captures Note Ons into memory. The runner checks events and same-build PCM, then runs the upstream golden comparison separately at its original quantization and tolerance.

The other fixtures construct snapshots and commands in memory or inject synthetic MIDI messages through the fake port. RT-04's sample-load check uses an in-memory SFZ and generated 64-frame square wave. RT-01 and the full retirement scenario in RT-02 use integer generations to replay source-level ownership decisions. The allocator probe is scoped to replaceable ordinary C++ allocations and frees in the scripted callback, UI and teardown paths. It leaves aligned allocations, direct C allocation, helper thread allocation and private saturation branches outside its coverage. Callback state is not modified to force those branches.

`manifest.txt` records the source and test commits, host and command exits. `offline-1.log` and `offline-2.log` hold traces from independent processes. `semantic-diff.log` compares both excluding host timing. `timing-*.log` contain callback measurements. Each last short block uses its actual frame budget. Timing is specific to this host, this fixture and the conditions of its run.
