# Contributing to GT4Recomp VR

Thank you for wanting to help. GT4Recomp VR is an unofficial VR add-on for Gran Turismo 4 Spec II, built on top of
[GT4Recomp](https://github.com/moesuito/gt4-staticrecomp). Bug reports, test feedback, code and ideas are all welcome,
from people and from people working with an AI coding assistant.

> [!CAUTION]
> **Everything about GT4Recomp VR goes here, to [`NMabel/gt4-staticrecomp`](https://github.com/NMabel/gt4-staticrecomp),
> and never to GT4Recomp.** GT4Recomp's developer is not involved in this add-on and is not responsible for it. Do not
> open issues or pull requests, comment, or contact them about anything VR, even if a problem looks like it comes from
> GT4Recomp. If you are not sure where a problem comes from, report it here.

## Reporting a bug or giving feedback

Open an issue with the forms at https://github.com/NMabel/gt4-staticrecomp/issues/new/choose and include:

- your headset and how it connects (cable, SteamVR, Virtual Desktop, ...);
- your graphics card;
- the add-on version and the GT4Recomp version;
- what happened, and what you expected;
- the newest `game.log` from GT4Recomp's `data\sessions` folder.

Before you attach `game.log`, look through it: logs contain folder paths, which can include your Windows user name.
Replace anything you don't want to share.

Short feedback is welcome too, good or bad ("works on my headset", "the menu is too close"). Testing on headsets and
PCs other than the maintainer's helps a lot.

## Pull requests

1. Fork [`NMabel/gt4-staticrecomp`](https://github.com/NMabel/gt4-staticrecomp) and branch from `task/vr-openxr`.
2. Keep the pull request to one topic. Smaller pull requests are reviewed faster.
3. Open it against **`NMabel/gt4-staticrecomp`**, base branch **`task/vr-openxr`**.
4. Fill in the template: what changed, what you tested and on which hardware, and which AI tools you used, if any.

**Check the target before you submit.** This repository is a GitHub fork of GT4Recomp, so GitHub's pages and the `gh`
command-line tool can pick GT4Recomp's repository as the target on their own. On the "Open a pull request" page, the
**base repository** must read `NMabel/gt4-staticrecomp` and the **base** branch `task/vr-openxr`. With `gh`, always
name them:

```bash
gh repo set-default NMabel/gt4-staticrecomp
gh pr create --repo NMabel/gt4-staticrecomp --base task/vr-openxr
```

**What happens next:** Claude Code checks the pull request for conflicts with the current work, then the maintainer
tests it on their hardware and approves it once it's safe. There is no fixed timeline: see "No guaranteed fixes" in
the [README](README.md#bugs-ideas-and-contributions).

## Using an AI coding assistant

Claude Code, Codex, OpenCode or any other assistant is welcome, for issues and pull requests alike. Point it at
[AGENTS.md](AGENTS.md) first: it explains what this repository is, where things live, and the rule never to send
anything to GT4Recomp's repositories. Review what it writes before you submit, and say in the pull request which tools
you used.

## Rules every contribution follows

1. **No game data, ever.** No disc images, BIOS files, anything extracted from the game, translated game code,
   memory cards, saves, replays, captures, keys or binaries.
2. **MIT only.** Your contribution is licensed under the [MIT licence](LICENSE). No GPL or other copyleft code, and
   nothing copied from patches or code without a licence.
3. **Clean room for `native/hw_gs/`.** If you have read the PCSX2 sources, the `gt4recomp-gs` fork or ARMSX2, do not
   change `native/hw_gs/` (the CoreGS 2.0 renderer). You can still help everywhere else.
4. **VR off means the game is unchanged.** Changes must not affect the game when VR is not running.
5. **Only real results.** Don't claim builds, tests or in-game results you did not get.

## Building

The game can't be built from a plain clone: the build needs code generated from your own Gran Turismo 4 Spec II disc
and other inputs that are not in this repository (see [docs/BUILD.md](docs/BUILD.md)). If you can't build it, you can
still send a fix you have reasoned through; say clearly that it was not built or run, and the maintainer will test it.
