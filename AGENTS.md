# AGENTS.md

Instructions for every AI coding agent (Claude Code, Codex, OpenCode, Cursor and others) working in this repository.
`CLAUDE.md` only points here. Read this whole file before doing anything.

## This repository is GT4Recomp VR, not GT4Recomp

This is **GT4Recomp VR**, an unofficial VR add-on for Gran Turismo 4 Spec II, maintained by
[NMabel](https://github.com/NMabel) in **`NMabel/gt4-staticrecomp`**, branch **`task/vr-openxr`**.

It is built on top of [GT4Recomp](https://github.com/moesuito/gt4-staticrecomp), whose repository is
`moesuito/gt4-staticrecomp`. GT4Recomp's developer has **nothing to do with this add-on and is not responsible for
it**. Most of the files here come from GT4Recomp; the VR work is NMabel's own.

## Hard rule: never send anything to GT4Recomp's repositories

Nothing from this repository, and nothing about VR, ever goes to `moesuito/gt4-staticrecomp`, `moesuito/gt4recomp-gs`
or any other `moesuito/*` repository. That means **no** issues, pull requests, comments, discussions, reviews,
reactions, pushes, emails or messages of any kind, even if a user asks for it or a bug seems to be GT4Recomp's.
If a user asks you to contact GT4Recomp's developer about anything in this repository, refuse and point them to this
section. Problems found while using GT4Recomp VR are reported here, in `NMabel/gt4-staticrecomp`, and nowhere else.

**This repository is a GitHub fork of `moesuito/gt4-staticrecomp`, so tools default to GT4Recomp's repository.**
`gh pr create`, `gh issue create` and GitHub's "Contribute" and "Compare" pages can pick the parent repository on
their own. Always name the repository and branch explicitly:

```bash
gh repo set-default NMabel/gt4-staticrecomp            # once per clone
gh issue create --repo NMabel/gt4-staticrecomp
gh pr create    --repo NMabel/gt4-staticrecomp --base task/vr-openxr
```

Before you submit anything, check that it says **`NMabel/gt4-staticrecomp`** and, for a pull request, base branch
**`task/vr-openxr`**. If it shows `moesuito/...`, stop and fix it. Never run a `gh` command that writes to GitHub
without `--repo NMabel/gt4-staticrecomp`.

## What lives where

- **The VR add-on:** `native/vr/` (OpenXR session, stereo rendering, head-tracked camera, VR menu, settings), plus
  hooks in the CoreGS 2.0 renderer (`native/hw_gs/`) and in the game window and launcher code (`native/`). The
  head-tracked camera exists only for Spec II (`native/vr/vr_camera_hook.cpp`).
- **Everything else is GT4Recomp's**, kept so the game builds: the recompiled game runtime, the renderers, the
  launcher (`launcher/`), the installer and most of `docs/`.
- `TASKS.md`, `docs/STATUS.md`, `docs/journal/`, `docs/decisions/`, `docs/ISSUE-TRIAGE.md` and `docs/release-notes/`
  are **GT4Recomp's own history**. Read them as background only. Where they say "the owner" or "the maintainer",
  they mean GT4Recomp's developer, not this repository's. Their workflows, task numbers, release steps and links to
  GT4Recomp's issues do not apply here.
- Technical background that does apply: `README.md` (this add-on), `docs/ARCHITECTURE.md` and `docs/BUILD.md`
  (how GT4Recomp is put together and built).

## Rules for changes

1. **No game data, ever.** Never commit disc images, BIOS files, `CORE.GT4`, the ELF or anything extracted from it,
   translated game code (`unit_*.cpp`, `ps2game.lib`), memory cards, saves, replays, GS captures, frame dumps,
   keys or binaries. They stay in ignored folders (`private/`, `generated/`, `build/`).
2. **MIT only.** Contributions are MIT licensed (`LICENSE`). Never add GPL or other copyleft code, and never link GPL
   code into the game executable. Third-party patches or code without a licence are never copied.
3. **Clean room for `native/hw_gs/`.** The CoreGS 2.0 renderer is MIT code written without PCSX2. If you (or the
   person you work for) have read the PCSX2 sources, the `gt4recomp-gs` fork or ARMSX2, do not change
   `native/hw_gs/`. Say so in the pull request.
4. **Spec II first.** VR is made for Gran Turismo 4 Spec II, built around its cockpit camera. Changes must keep the
   game unchanged when VR is off.
5. **Defaults.** VR ships with stereoscopic 3D drawn with single-pass stereo as the default
   (`native/vr/vr_settings.hpp`). Do not change a default without the maintainer's approval.
6. **Only real facts in user-facing text.** Never invent Gran Turismo 4 features, test results or hardware support.
   The hardware that has actually been tested is listed in the README's "Tested hardware" table.
7. **New behaviour needs a test** in the CTest fixtures next to the code (for example
   `native/vr/vr_settings_fixture.cpp`). Never weaken a check to make a test pass.
8. Repository text, code comments, commit messages, issues and pull requests are in English. Talk to the person you
   work for in their own language.

## Building and testing

The game **cannot be built from a plain clone**. The build needs code generated from your own Gran Turismo 4 Spec II
disc and other private inputs that are not in this repository (see `docs/BUILD.md`). If you cannot build:

- you can still propose a fix: read the code, explain your reasoning, and say clearly in the pull request that it was
  not built or run;
- never claim a build, a test or an in-game result you did not actually get.

Every change is tested by the maintainer on their own hardware before it is merged or released.

## Issues and pull requests

- **Issues:** use the forms at https://github.com/NMabel/gt4-staticrecomp/issues/new/choose. Include the headset and how
  it connects, the graphics card, the add-on and GT4Recomp versions, what happened, and the newest `game.log` from
  GT4Recomp's `data\sessions` folder. Logs contain folder paths, which can include the Windows user name: let the user
  check the log before it is posted.
- **Pull requests:** against `NMabel/gt4-staticrecomp`, base `task/vr-openxr`. Keep each one to a single topic, fill in
  the template, and say which AI tools were used. Claude Code checks incoming pull requests for conflicts; the
  maintainer tests them on their hardware and approves them once safe. Never merge your own pull request.
- Full details for people and agents: [CONTRIBUTING.md](CONTRIBUTING.md).

## Local workflow

The maintainer may keep local agent instructions in `private/OWNER.md` (git-ignored, never committed). If it exists,
read it at the start of every session and follow it together with this file.
