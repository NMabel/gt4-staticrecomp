<div align="center">

# GT4Recomp VR

**Gran Turismo 4 Spec II in your PC VR headset.**<br>
Head-tracked cockpit, stereoscopic 3D, on top of GT4Recomp.

<!-- VIDEO: put the GitHub video link (https://github.com/user-attachments/assets/...) on its own line here -->

</div>

> [!NOTE]
> **Unofficial add-on.** GT4Recomp VR is not made, supported or endorsed by the developer of
> [GT4Recomp](https://github.com/moesuito/gt4-staticrecomp). Please don't ask them for help with VR:
> [open an issue here](https://github.com/NMabel/gt4-staticrecomp/issues) instead.

> [!IMPORTANT]
> **You need your own copy of Gran Turismo 4 Spec II** and GT4Recomp. This add-on contains neither the game nor
> GT4Recomp; it adds VR to the GT4Recomp you already have.

## Download

> [!CAUTION]
> **This repository is the only original source of GT4Recomp VR.** The add-on is published only on this
> repository's [Releases](https://github.com/NMabel/gt4-staticrecomp/releases) page. If you got it anywhere else
> (another website, a re-upload, a Discord or forum post, a bundle with other files), be careful: it may have been
> changed, and it may not be safe to run. When in doubt, download it again from here.
>
> To check a download, compare its SHA-256 with the `SHA256SUMS` file attached to the release. In PowerShell:
> `Get-FileHash .\GT4Recomp-VR-addon-*.zip`

Each add-on is built for one exact GT4Recomp version and refuses to start on any other.

| VR add-on | Made for GT4Recomp | Status | Download |
| :-- | :-- | :-- | :-- |
| **0.1.0** | [1.3.0-rc16](https://github.com/moesuito/gt4-staticrecomp/releases/tag/v1.3.0-rc16) | Testing | [GT4Recomp-VR-addon-0.1.0-for-1.3.0-rc16.zip](https://github.com/NMabel/gt4-staticrecomp/releases/tag/vr-v0.1.0-rc16) |

## Why Spec II

<p align="center">
  <img src="docs/vr-media/vr-cockpit-1.webp" alt="Cockpit view in VR, racing through a city circuit" width="49%">
  <img src="docs/vr-media/vr-cockpit-2.webp" alt="Cockpit view in VR, hands on the wheel of a red classic car" width="49%">
</p>

I chose **Gran Turismo 4 Spec II** because it features a **cockpit camera**, which the original Gran Turismo 4 does
not have. The VR works on top of two extra cameras that Spec II provides, the cockpit camera among them, and on the
bonnet and roof cameras as well. In those views the camera follows your head and you see the race in stereoscopic 3D.

The original Gran Turismo 4 (v2.00) still runs normally in GT4Recomp, without VR.

## Requirements

- Windows 10 or 11, 64-bit
- A PC VR headset with an OpenXR runtime (SteamVR or another)
- A graphics card that runs GT4Recomp's CoreGS 2.0 renderer
- [GT4Recomp 1.3.0-rc16](https://github.com/moesuito/gt4-staticrecomp/releases/tag/v1.3.0-rc16) with your own
  Gran Turismo 4 Spec II disc image

### Tested hardware

| | |
| :-- | :-- |
| **Headset** | Valve Index, through SteamVR |
| **Graphics card** | NVIDIA GeForce RTX 4060 |

The Valve Index is the only headset I have, so GT4Recomp VR has not been tested or run on any other headset yet,
especially headsets that connect through **Virtual Desktop** or similar streaming apps. The add-on uses OpenXR, the
standard most PC VR headsets support, so I expect it to work on most headsets that can run OpenXR. If you try it on
another headset, please [tell me how it went](#bugs-ideas-and-contributions), good or bad.

## Install

1. **Install GT4Recomp 1.3.0-rc16**, add your Spec II disc image and play Spec II once, so GT4Recomp prepares the game.
2. **Close GT4Recomp** and extract the add-on zip into the GT4Recomp folder (the one with `GT4Recomp.exe`).
   A `vr` folder appears next to the `game` folder.
3. **Start SteamVR** (or your OpenXR runtime).
4. **Double-click `Play Spec II in VR.cmd`.**

Nothing in GT4Recomp is changed or replaced, and your saves and settings are shared with normal play. If GT4Recomp
updates itself to another version, the add-on stops with a message until an add-on for that version is out.

## Getting the VR view

When a race starts, **cycle through the cameras** with the game's change-view button until you get the stereoscopic
view (cockpit, bonnet or roof). The other cameras, the menus and the replays are shown on a large flat screen in
front of you.

## Controls

| Key | What it does |
| :-- | :-- |
| **F2** | Opens the VR menu: screen size and distance, render resolution, HUD, head shake and more. The controller works in it while it is open. |
| **F3** | Shows or hides the performance HUD. |

Stereoscopic 3D with single-pass stereo is the default (F2, OPTIMIZATIONS section). Your VR settings are saved in
`user\config\vr.ini`, or in `%APPDATA%\GT4Recomp\config\vr.ini` for an installed GT4Recomp.

## Troubleshooting

<details>
<summary><b>"This VR add-on is made for GT4Recomp 1.3.0-rc16, and this folder has another version"</b></summary>

The add-on only runs on the GT4Recomp version it was built for. Install
[1.3.0-rc16](https://github.com/moesuito/gt4-staticrecomp/releases/tag/v1.3.0-rc16), or check the
[Download](#download) table for an add-on made for your version.
</details>

<details>
<summary><b>"The VR files are missing"</b></summary>

Extract the whole zip into the GT4Recomp folder, so the `vr` folder sits next to the `game` folder and
`Play Spec II in VR.cmd` sits next to `GT4Recomp.exe`.
</details>

<details>
<summary><b>"GT4Recomp's game folder is missing files"</b></summary>

Open `GT4Recomp.exe` once so it can repair its `game` folder, then start the add-on again.
</details>

<details>
<summary><b>The game opens on the monitor, but nothing shows in the headset</b></summary>

The game could not reach an OpenXR runtime and went on as a flat-screen game. Start SteamVR (or your runtime)
before `Play Spec II in VR.cmd`, and make sure it is set as the default OpenXR runtime.
</details>

<details>
<summary><b>The race is on a flat screen, not in 3D</b></summary>

Cycle through the cameras with the change-view button until you reach the cockpit, bonnet or roof view.
</details>

<details>
<summary><b>I changed a VR setting and want the defaults back</b></summary>

Delete `vr.ini` (see [Controls](#controls) for where it is). The next start uses the defaults.
</details>

<details>
<summary><b>Something else went wrong</b></summary>

See [Bugs, ideas and contributions](#bugs-ideas-and-contributions) below.
</details>

## Bugs, ideas and contributions

> [!NOTE]
> **GT4Recomp VR is built with [Claude Code](https://claude.com/claude-code)**, Anthropic's AI coding assistant.
> I direct the work and test every build on my own hardware, but expect a few small mistakes here and there.

**Reporting a bug.** [Open an issue](https://github.com/NMabel/gt4-staticrecomp/issues) with:

- your headset and how it connects (cable, SteamVR, Virtual Desktop, ...);
- your graphics card;
- the add-on version and the GT4Recomp version;
- what happened, and what you expected;
- the newest `game.log` from GT4Recomp's `data\sessions` folder.

I hand issues to Claude Code, which looks into them and works on a fix. I then test the fix on my hardware before
it goes into a release.

> [!WARNING]
> **No guaranteed fixes.** Claude Code does most of the heavy work here, in C++, a language I don't practically use
> other than C# (I also don't maintain Core GS 2.0, which is GT4Recomp's own purpose-built renderer), so the project
> depends on it.
>
> My Claude plan only allows a limited amount of use, and I share it with other personal projects. When it runs out,
> work pauses on my end until it renews, so I can't promise when, or whether, a given problem gets fixed by me alone.

**Already using an AI harness?** Claude Code, Codex, OpenCode or any other AI coding assistant is welcome. Use it to
open your issue or a pull request: let it read your `game.log`, describe the problem and even suggest a fix. On my
side, Claude Code picks it up and tries to find a solution. Point your assistant at [AGENTS.md](AGENTS.md) first.

> [!CAUTION]
> **Send everything here, never to GT4Recomp.** This repository is a GitHub fork of GT4Recomp, so GitHub and the `gh`
> tool may offer GT4Recomp's repository as the target of an issue or pull request. Always check it says
> `NMabel/gt4-staticrecomp` (branch `task/vr-openxr`). GT4Recomp's developer is not involved in this add-on.
> Details: [CONTRIBUTING.md](CONTRIBUTING.md).

**Pull requests.** Improvements are welcome. When a pull request comes in, Claude Code checks it for conflicts with
the current work, then I test it on my hardware and approve it once it's safe.

**Testers wanted.** I'm the only tester, with one headset and one PC, so your feedback really helps and speeds
things up. Even a short report counts, good or bad: "works on my headset", "stutters on the Nordschleife", "the menu is too
close". Post it as an [issue](https://github.com/NMabel/gt4-staticrecomp/issues) with your headset and graphics card.

**Human hands are always welcome too.** You don't need an AI to help: bug reports, testing on other headsets, code
and ideas from people are just as appreciated.

## Uninstall

Delete the `vr` folder, `Play Spec II in VR.cmd` and `README-VR.txt` from the GT4Recomp folder.

## Credits and license

- Built with [Claude Code](https://claude.com/claude-code).
- [GT4Recomp](https://github.com/moesuito/gt4-staticrecomp), the static recompilation of Gran Turismo 4 this add-on
  is built on.
- The VR add-on code is MIT licensed, like GT4Recomp. `openxr_loader.dll` is the Khronos OpenXR loader, Apache
  License 2.0.
- Gran Turismo is a trademark of Sony Interactive Entertainment. This project is not affiliated with Sony or
  Polyphony Digital.
