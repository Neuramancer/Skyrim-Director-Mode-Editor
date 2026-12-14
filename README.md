# Director Editor

In-game companion to the Director Recorder for Skyrim SE/AE (1.6.1170). It is a separate mod: it never needs the Recorder installed, and the two only share files (recordings in `Documents\My Games\Skyrim Special Edition\SKSE\DirectorModeRecordings`). Requires SKSE and the SKSE Menu Framework.

## Existing features
- Section "Director Editor" > "Playback" in the SKSE Menu Framework window.
- Lists and loads `.dmz` recordings (the compact format written by the Director Viewer) and plain `.jsonl` recordings straight from the Recorder (read as a stream; only the camera is kept).
- Camera playback: takes over the game camera and plays the recorded camera path, with pause, time slider and speed.
- Log file: `SKSE\DirectorEditor\DirectorEditor.log`.

## Version history
### 0.3
- Fixed: game froze on start. The camera update used to queue itself on the game's task list every time it ran; a separate helper thread now queues one update at a time, and only while playback is on.

### 0.2
- New: also reads `.jsonl` recordings, so the Recorder's files show up in the Editor with no conversion.
- Still: camera playback only; cuts, rigs, actors and bones not yet.

### 0.1 (first build; build files fixed: PCH.h added, CMake form copied from the Recorder)
- New: separate project, `.dmz` reader (port of the viewer's format), camera playback test.
- Not yet: cuts, camera rigs and adjustments from the viewer, actor and bone playback.
- Untested: written without being compiled; camera takeover may need fixes.
