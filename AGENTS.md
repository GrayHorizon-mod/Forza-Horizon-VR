# Notes for AI coding tools

Read this before changing anything. People: see `CONTRIBUTING.md`; the folders and the build steps are in the
build guide (`BUILDING.md` on the main page, `README.md` in a source-only copy).

GrayHorizon is a set of VR mods for four games. Each mod is one DLL loaded into the running game, hooking Direct3D 12
and OpenXR. A small mistake can crash the game, freeze the GPU or make someone feel sick in the headset.

## Rules

- **FH3: never change the game's own code bytes**, not even briefly. The game crashes at the next load. Use data,
  vtable copies, import and API hooks, as the existing code does.
- **No game files or SDKs in the repository**: no game code, assets or dumps, and no DLSS or FSR SDK files
  (`FH4VR/third_party` is ignored by git on purpose).
- **No network calls or data collection** beyond the update check that Settings already has.

## Making a change

- Keep it small and about one thing. No mass reformatting, renaming or "clean-up" along the way.
- **Leave the history comments alone.** The dates, issue numbers and failed attempts explain why odd-looking code is
  the way it is. Read them before you simplify something.
- The `gh*.inc` files exist once per game. Some copies are identical, others differ a little on purpose. If a fix
  belongs in all four, carry it over by hand; don't copy one file over another without comparing them first.
- Offsets, patterns and structures belong to one game. Never assume that one from FH5 also fits FH6.
- Hooks run every frame, often on the game's render thread. Don't add file access, waits or allocations there, and
  limit logging (most lines are written once, or every 5 seconds).
- Put risky new behaviour behind an ini key, so a player can turn it off.
- Text shown to players goes through the translation macros (`GhTr`, `GhFmt`, `Tr`, `Tf`, `N_`). After changing any,
  run `python extract_strings.py --merge` and then `--check` in `FHVRSettings/lang`.

## Before you say it works

- Run `build.bat` in every folder you changed. It ends with `BUILD OK`.
- There are no automated tests. **A build is not a test**: these changes can only be checked in the game, with a
  headset on. If nobody did that, say so in the pull request.
- Say which game, store version, graphics card, headset and OpenXR runtime were used, and add the log
  (`gh3vr.log` to `gh6vr.log`) if you have one.
- Never make up a test result, a log line or a frame rate.
