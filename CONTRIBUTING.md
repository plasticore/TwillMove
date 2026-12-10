# Twill Move: local fork workflow

Twill Move is a long-lived fork of Twill Studio. The product trunk is local `main`, not `upstream/main`. Keep this checkout local unless the owner explicitly approves a remote and a push. The existing `upstream` is fetch-only; its push URL is `no_push`. Local Git defaults to `push.default=nothing`; this checkout also has a local push-deny hook. Do not bypass it. The hook is checkout-local and must be reinstalled manually in any new clone before work.

## Upstream intake

- To inspect upstream, use `git fetch upstream`, then inspect individual commits and dependencies without altering product history.
- Do not pull, merge, or rebase the upstream branch into Twill Move. Only small DSP fixes and SDL2, PortMaster, or NextUI compatibility patches should be considered for selective `git cherry-pick -x <commit>` on a dedicated feature or fix branch.
- Before cherry-picking, check against the M0 realtime baseline: no callback allocation/free or blocking I/O, no unsafe Snapshot retirement, and no regression to Stop, MIDI note ownership, queue-backpressure or helper behavior. Reject patches that assume the upstream scheduler or data model still applies.

## Features, commits, and milestones

- Once pending product changes have been explicitly integrated into `main`, branch each feature from that trunk: e.g. `feat/p2-scale-system`, `feat/p3-performance-input`, or `fix/scheduler-note-release`. Build and verify the relevant runtime paths before merging a feature branch back to local `main`.
- Use Conventional Commits: `<type>(<scope>): <subject>`, e.g. `feat(scale): add scale quantization`, `fix(scheduler): keep note-off ownership`, `chore(git): update local guard`, or `docs(brief): clarify launch rules`.
- Use annotated milestone tags only on committed stage snapshots. `v0.1.0-m0-realtime` pins the committed, post-fix serial baseline; `v0.2.0-m1-session` pins the committed 8×8 prototype. Reserve `v0.3.0-p0-bridge` and `v0.4.0-p1-clip-editor` until the owner approves a clean commit boundary for each stage. Do not tag older commits as a proxy for uncommitted work.

## License and local data

- Keep `LICENSE` (GNU GPL v3), original copyright notices and all third-party licenses. The CC0 declaration applies to the documented bundled factory samples, not to the source or arbitrary third-party content.
- Do not open the fork using the upstream default data directory. Use an absolute, dedicated `TWILL_DATA_DIR` for native desktop development, e.g. `$HOME/Desktop/TwillMove/session-data`; the macOS `--session` path on the current development worktree requires that override. Keep original saves untouched.
- Permanent identity/storage separation is a separate product change. Before any packaged fork distribution, approve and assign distinct desktop preference identifiers, handheld Pak/application and data names, and web persistence namespace. Do not migrate upstream data implicitly. Git ignore rules cover generated project/audio workspaces, not bundled samples or golden fixtures.
