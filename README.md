# Director Mode: Editor

In-game companion to Director Mode: Recorder for Skyrim SE/AE (1.6.1170). It is a separate mod: it never needs the Recorder installed, and the two only share files (recordings in `Documents\My Games\Skyrim Special Edition\SKSE\DirectorModeRecordings`). Requires SKSE and the SKSE Menu Framework.

## Existing features (as of 0.31.0)
- Radial menu (0.24): press Shift+R. Rings: Recording (start/stop, marker, clear markers, skin dump; needs Recorder build 29), Playback (play/stop, pause, slower, faster, timeline), Camera (modes), Tools (clean up copies, restore NPCs, settings panel). Click the middle or press Esc to close. It replaces the old keyboard shortcuts of the Recorder (they switch off while the Editor is installed).
- Attached parts (0.30, needs Recorder build 36): ovipositors, tentacles, tails and other meshes or nodes that scripts show, hide or scale are shown, hidden and scaled the same way on the stand-ins. The log line "Attach: actor ..." says how many recorded parts were found on the stand-in and lists missing ones.
- Light on the camera (0.30): a plain light from the game's own lights follows the camera during playback (checkbox and "Next light" button on the Playback page; the log says which light is used). Removed when playback ends.
- New timeline (0.29): a bar at the bottom of the screen, drawn over the game, that opens by itself when playback starts and never pauses anything. Has its own mouse pointer (moves with the mouse unless Shift is held), a scrub bar, Pause/Resume, -5 s/+5 s, 0.5x/1x/2x and Stop. Uses no keys.
- Menu pages (0.29): Playback, Actors and gear, Alignment, Faces and bones, Debug, each with short labels and hover tips.
- Timeline window (0.24, the old one, kept for comparison; it pauses the world while open): scrubber, play/pause/stop, -5 s/+5 s, speed buttons, camera bookmarks (kept while the game runs).
- Camera system, step 1 (0.24, fixed in 0.25): recorded camera, free fly, first person, behind locked, behind with lag (rubber band), side left/right, face cam, with distance, height, aim height (face/chest/hips/feet), orbit and lag time. The rigs follow the recorded player track. Camera axes are fixed (forward +Y, up +Z, checked against a real recording).
- Free fly (0.25): our own fly camera that starts from the current view. Hold Shift and move the mouse to look (the mouse is a normal mouse otherwise, as in Photo Mode); Shift + left mouse button = up, Shift + right mouse button = down; W A S D move; speed slider. No other keys are used (keys are scarce in the modlist).
- Your real character is hidden during playback (0.25.1): her model is hidden and shown again when playback ends or the zone changes. She is NOT moved (0.25 moved her away, which stopped the world loading around the scene). Checkbox in the panel turns it off.
- NPC copy cleanup (0.25): finds runtime-made copies of NPCs whose original is loaded and removes them (normal = AI off like our stand-ins; wide = any copy, skipping followers, summons and commanded actors). Radial menu Tools ring and two buttons in the panel; also runs when a save loads and at playback start.
- Seeking (0.25): scrubbing resynchronises the crowd at once (stand-ins come back immediately, nobody is blocked by the old 8 s retire wait).
- Timeline window has a folder drop-down, a recording drop-down and a Load button (0.25).
- Recording and playback never run together (0.23): Play stops a running recording first; starting a recording stops a playback (needs Recorder build 28).
- Bone playback copies rotations only by default (0.23); positions and scale are opt-in ("Also copy bone positions and scale"). Fixes folded spines and stretched skeletons on stand-ins whose body differs from the recorded one.
- Crowd that follows the action (0.22): every second the Editor brings in recorded actors who have arrived near the camera (summoned NPCs included) and sends away stand-ins whose actor has left. Limit slider: 0 = all (default), up to 200. Each zone change resets the old zone first.
- Gear follows the recording (0.22): stand-ins undress, change clothes or take their shoes off exactly when the recording says so (sex scenes, looting). Fixes the heels floating above partners in scenes.
- Bone data is shared fairly over the whole recording (0.22), so actors in later zones animate too, not only the first minutes.
- Debug button "clean up duplicate copies of your character around here" (0.22).
- Leftover cleanup (0.21): every stand-in is listed in `standins.txt`; copies left by a crash, quit or autosave are deleted when a save loads and at the next playback. Extra copies of the player base with AI off are swept too.
- Recorded actors whose own form is not in this save (temporary forms, e.g. spawned draugr) are replaced by a plain NPC of the same race and sex (0.21).
- Other recorded actors as stand-ins, dressed from recorded gear (0.20).
- Section "Director Mode: Editor" > "Playback" in the SKSE Menu Framework window.
- Lists and loads `.dmz` recordings (DMZ1 from the Viewer, DMZ2 from Recorder build 19) and plain `.jsonl` recordings (read as a stream; only the camera is kept).
- Recordings can sit in sub-folders (Recorder build 19 makes one folder per recording); a folder drop-down at the top picks which folder is listed, newest first, with parts in natural order (part2 before part10).
- Auto-travel to the recorded place on play, through each zone change in the recording, and back at the end (Recorder build 20+ recordings).
- Saved starting place: the place and position you start from is written to `SKSE\DirectorMode_Editor\start.txt` before any travel. "Return to saved start" and "Forget saved start" buttons in the panel. It is cleared after a successful return.
- Freeze NPCs: everyone around you has their AI switched off during playback and on again afterwards (also at every zone change). The list is saved to frozen.txt in the Editor's SKSE folder; a "Restore NPCs" button appears if it is left over after a crash.
- Stand-in actor: a copy of your character follows the recorded player's path (position and facing) and, experimentally, her bones, during playback.
- Camera playback: takes over the game camera and plays the recorded camera path, with pause, time slider and speed.
- Log file: `SKSE\DirectorMode_Editor\DirectorMode_Editor.log`.
- Live SexLab scenes (0.31): where the recording has a SexLab scene, SexLab itself plays it on the stand-ins (same animation and stage), so PPA, BJ Physics, lip sync and voices behave as in the live game. The recorded bone playback stays as the fallback.
- Controls panel on the timeline bar (0.31): move pad (up / left / forward-back round button / right / down), scene buttons, camera light sliders and camera modes.

## Version history

### 0.31.0
- NEW: live SexLab bridge. When the playhead enters a recorded SexLab scene the Editor starts a real SexLab thread on the stand-ins (forced to the recorded animations, no beds), centred on a marker at the recorded position, and follows the recording's stage and animation changes. If any SexLab call fails the log says why and the bone playback keeps driving the actors. Playback end, moving before the scene, or switching Live off ends the SexLab scene.
- NEW: "Controls" button on the timeline bar opens a panel: Move (scene or one actor: up, left, round forward/back button, right, down, turn, reset), Scene (live on/off, hold at end, stage back/forward, animation back/forward, random, swap positions, next actor, follow recording), Light and camera (light on/off, brightness, colour, saturation, camera modes, fly speed). No new keys.
- NEW: camera light brightness / colour / saturation sliders (replace "Next light"), in the panel and the Playback menu page.
- FIX: giant creatures (for example giant spiders) now pick the stand-in whose name matches the recorded actor, so they no longer sink or get the wrong scale.
- FIX: RaceMenu overlay nodes ("[Ovl") no longer use up the attached-parts list.
- Honest limits: "Animation" buttons cycle only the animations of the recorded scene; one-actor adjust uses SexLab's own 0.5-unit steps; the SexLab bridge is untested until the first run.

### 0.30.0
- Light on the camera (new), with a "Next light" button to try other candidates.
- Attached parts (new): reads the `att` list of Recorder build 36 and shows / hides / scales those nodes on the stand-ins; logs which parts could not be found.
- Partners are no longer moved sideways by the canal alignment (0.29.0 pushed the male partner 12 units into Trixy's head). The distance from the penis tip to the nearest mouth / vagina / anus path is only logged.
- Surface contact: creatures are left out of the comparison (they measured 30 units off and spoiled the common value); your character is always brought onto the surface directly (she was left floating in the spider scene).
- Cheek, nose and throat bones are copied too (BJ Physics moves them).
- The log now notes every scale change with its time.

### 0.29.0
- Recorded size (scale) of every actor is now applied on playback, so partners are the same size as in the recording (SexLab resizes actors at the start of a scene).
- Surface contact rewritten: the downward ray ignores actors (their capsules were being read as floor, which floated everyone 2 to 3 ft up in 0.28.0), rejects hits that start inside geometry, and measures real depth. Comparative logic: if every actor is off by about the same amount it is treated as a systematic offset and left alone; only differences between actors are corrected, in small steps (scene actors up to 12 units, others up to 6 and only when close).
- Canal alignment: the tip node of the penis is found by name (Genital, Penis, Schlong, SOS) and farthest from the pelvis; the log lists the nodes found and the distance from the tip to the nearest canal path.
- New timeline (see above). The old timeline stays.
- Menu split into pages; height, canal-limit and margin sliders removed: one "Auto-align everyone" switch replaces the manual controls.

### 0.28.0
- Surface contact (new): every stand-in is checked against the surface under its body (floor, bed, ground, cliff) with a physics ray and nudged until its lowest body part rests on it. Nothing pokes through, nothing floats, whatever SexLab or the heel fix did to the height. Checkbox plus a "Surface margin" slider. The log shows the first "Contact:" corrections.
- Canal alignment (new): reads the PPA override configs (Data\SKSE\Plugins\ppa-override-configs, mouth / vagina / anus paths per actor), rebuilds each path on the live skeleton and nudges the partner sideways so that the tip of his penis lies on the path. Limit slider (default 20 units). The log shows "Canals: N configs loaded" and the first "Canal:" corrections.
- Footwear is now equipped last on stand-ins (the heel fix only works when shoes go on after everything else).
- Timeline window: closed for the start of playback and reopened 6 seconds after the camera takes over.
- Face: four checkboxes (expressions, modifiers, phonemes, custom) to test which face data plays; the log notes when the game overwrites what we wrote ("Face: the game changed group...").

### 0.27.0
- Faces and lips (new): the recorded expression, modifier, phoneme and custom face values are written onto the stand-ins every frame (your character and the nearby actors). Checkbox "Play back faces and lips". The log shows "Face: wrote N values" for the first few frames.
- Genital, mouth and soft-body bones (new): bones with Genital, Penis, Scrot, Vagina, Pussy, Clitor, Anus, Labia, Breast, Butt, Belly, Jaw, Tongue, Lip, Mouth or Teeth in the name now copy position and scale as well as rotation, so penetration alignment and BJ physics from the recording show up. Checkbox "Copy genital, mouth and soft-body bone positions and scale" (on by default).
- Height correction sliders (new): one for your character, one for the other actors, in game units (+ is up), for scenes where the stand-in sits too low or too high (heels). The 3-second log line now also shows the recorded height.
- The timeline window is closed when playback starts and reopens after the camera takes over, so scenes initialise properly.

### 0.26.0 (0.25.4 changes included)
- Scene props (new): objects that are not actors (tentacles, toys, spawned furniture) recorded by Recorder build 32 as `prop` lines are brought back during playback as copies of the same base form, moved and posed like the recording. Real objects that already exist in the world are not copied.
- Timeline window: the mouse cursor stays on while it is open and only goes to the camera while Shift is held in free fly; the game is not paused by it (uses the menu framework's pause switch, logged as "Timeline: SetWindowsPauseGame").
- Leftover props from a crash are removed with the other leftovers.

### 0.25.3
- The timeline window no longer pauses the game (paused actors did not load, undress or move while it was open).
- Camera rigs (first person, behind, lag, side, face) now aim at the copy's live body (head, chest, hips or root node) so they follow the body during a scene instead of the standing recorded position.
- Free fly: mouse look with Shift also works while the timeline is open; Shift + wheel up / down = faster / slower fly speed (slider range widened). Still no other keys.

### 0.25.2
- Free fly: Shift + mouse look and Shift + mouse buttons now work with the timeline window open (it was blocking them). Only Shift, the two mouse buttons and W A S D are used; arrow keys, I J K L, E, Space, Q, C and Ctrl are not used.
- Real character hiding: her model is now hidden on every tick on all of her 3D roots (the engine was showing her again between the old, slower refreshes).
- Timeline window: "Refresh list" button and automatic refresh every few seconds (new recordings appear without opening the SKSE menu); "Delete this recording folder..." with a confirmation step (only inside the recordings folder).
- NPC copy cleanup (normal) now also removes runtime copies of unique (named) NPCs even when the original is not loaded or the copy's AI is on.
- Writes `SKSE\DirectorMode_Editor\version.txt` so Recorder build 30+ names new recordings `Recorder_build_30_Editor_<version>_rec_<date>`.
- Diagnostics: "Diag:" log line every 3 s while playing (clone and crowd: 3D loaded, hidden flag, position; player model state) and "Camera zoom before/after" lines; the third-person zoom is put back after playback.

### 0.25
- Fix: camera presets aimed at the floor. The automatic axis measuring picked the wrong axes from a recording where the camera sat close to her; the axes are now fixed to the engine's real ones (forward +Y, up +Z), checked on real camera data.
- Fix: free fly did nothing (the engine's free camera update was switched off during playback). Replaced by our own fly camera (mouse and keys), starting where the camera was.
- Fix: recording could not start after a playback ("stopping playback" loop): the playback flag is now cleared when playback stops and at game start (and the Recorder build 30 ignores a stale flag).
- Fix: scrubbing back and forth now resynchronises the crowd immediately.
- New: real character hidden during playback and shown afterwards (0.25.1: not moved, because moving her broke actor loading).
- 0.25.1: free fly keys now work with the timeline window open; the log prints a "Fly:" status line every 2 s while free fly is on (position, windows open, focus, key and mouse seen).
- New: NPC copy cleanup (radial menu, panel, and automatic at load and playback start).
- New: folder and recording drop-downs and a Load button in the timeline window.

### 0.24
- New: radial menu, timeline window, camera rigs (see above). Not yet: rigs saved to a file next to the recording, director cuts, keyframed rigs, focal length/roll/shake (next steps of the camera system).

### 0.23
- New: recording/playback exclusion through shared signals with the Recorder.
- Changed: bone playback is rotation-only (plus root and pelvis positions) unless the new checkbox is on.

### 0.22
- New: crowd arrivals and retirements every second; actor limit 0 = all, up to 200.
- New: outfit changes played back from every look line of the recording.
- Fixed: bones were only kept for the first part of a recording (a shared budget ran out), so later zones stood in one pose. Now spread over time.
- New: debug cleanup button for leftover Trixy copies in all actor lists.
- Needs Recorder build 27 recordings for per-zone gear updates; older recordings still play with their first look and later changes.

### 0.21
- New: stand-in registry and leftover cleanup (see above).
- New: fallback NPC for recorded actors that do not exist in the save.
- New: log lines "Crowd: N recorded actors, M within range" and "Stand-in pose check" for troubleshooting zone changes.
### 0.20
- New: other recorded actors come back. At Play and after each zone change the Editor spawns stand-in copies (made from each actor's recorded base form) for up to 8 (slider 0-16) recorded actors that are near the camera at that moment, closest first. Each follows its recorded position and, for actors that were close to the camera, its recorded bones. Creatures use their own recorded skeleton.
- New: stand-ins are dressed from the Recorder's `look` events (what the actor was wearing at the start), Trixy's copy included. Checkbox "Dress the stand-ins from the recorded gear".
- New: the real actors that have a stand-in are hidden during playback and shown again afterwards (also at every zone change and on Stop).
- New: the loader keeps position tracks for all actors within about 55 m of the camera, and bone tracks for those within about 21 m (up to 20000 bone keys), so loading a long file uses more memory than before.
- OBody: a separate config (v3) adds "Trixy" to CBBE Curvy so OBody gives her stand-in that body.
- Not done yet: lip/face playback, continuous playback across parts, markers.

### 0.19
- Fixed: an old saved starting place (left by a crashed run) was kept as "home", so playback returned you to that old place instead of where you pressed Play. Now a saved start is only kept when you are already standing in the recorded place (a leftover from an interrupted run); otherwise your current place replaces it.
- NPC freeze now only touches the actors in the active (high) process list. 0.18 reported 8568 frozen actors, which cannot be right; the other lists are not trustworthy.

### 0.18
- Fixed the crash right after pressing Play in 0.17: the input-context check read the game's control stack wrongly and was removed. The Shift+R-after-playback issue is still open.

### 0.17
- 0.16 did not compile: this game-library version has no way to re-enable a disabled actor. Freeze now switches each NPC's AI off (combat stopped, they stand where they are) instead of disabling them, and switches it back on afterwards. They stay visible. Everything else from 0.16 is included.
- New diagnostic: the Editor logs the game's input contexts before and after playback and reports any context added during playback and still active (a suspect for the Recorder hotkey that stopped working after playback; this game-library version has no safe way to remove one, so it is logged only). Look for the log lines starting "Input".
### 0.16
- New: NPCs around you are indexed and disabled when playback starts (and after each zone change) and enabled again before you leave the area and when playback ends, so nobody attacks you or the stand-in and nobody moves. Checkbox to turn it off. The list is also written to frozen.txt, and a "Restore NPCs" button appears if it is still there after a crash.
- Improved: the stand-in's bones are now smoothed. The recording holds bones about 10 times a second, so 0.15 jumped from pose to pose; 0.16 blends between the poses before and after the current moment (rotation and position).
- Diagnostic and fix attempt: after playback, the camera could only be turned a limited amount (about two full turns each way). The Editor now logs the camera's yaw values before and after playback and brings them back into range when playback ends. If the limit is still there, the log lines starting "Camera angles" tell me what is stuck.
### 0.15
- Fixed: the stand-in still showed "0 bones". The recording writes the player's skeleton line before her actor line, so the Editor ignored it. Skeleton lines are now collected for every actor and the player's is picked at the end.
- Known issue: if the recorded start is in an outdoor cell that the game has not created yet (seen in the Wyrmstooth worldspace), the Editor cannot look the cell up and plays from where you stand ("could not find the recorded cell" in the log). Zone changes into interiors work.
### 0.14
- Fixed: game crash when Play was pressed with the slider at the end of a recording. The stand-in copy was created and deleted in the same instant, before the game had built its movement controller. The copy is now removed safely: not before it is 4 s old with its 3D loaded, disabled first, marked for delete 2 s later. Travel waits for the removal to finish.
- Fixed: the stand-in showed "0 bones". The check that finds the player's skeleton line compared one character too many (same kind of slip as in 0.10). Bone posing can now actually run.
- Fixed: starting Play from somewhere else in the same worldspace (for example Tamriel, away from Solitude) did not travel, so the recorded area stayed as low-detail LOD and the stand-in never loaded. Travel now also happens when you are more than 6000 units from the recorded start.
- Changed: after arriving, travel waits for the loading screen and the surroundings to finish before playback starts.
- Stand-in no longer updates until its 3D is loaded.
### 0.13
- New: your starting place is saved to a file (`SKSE\DirectorMode_Editor\start.txt`) the moment you press Play, before the Editor moves you anywhere. If the game crashes or you quit mid-playback, the Editor still knows where home is: the panel shows "Saved starting place" with a "Return to saved start" button (and "Forget saved start").
- Changed: if a saved start already exists (an earlier run did not get you home), Play keeps that one as home instead of replacing it with wherever you are now (this is what made report 3 end in the tavern). Press "Forget saved start" to drop it.
- New: stand-in actor. The Recorder already records the player's position, facing and bones. The Editor now reads that track and, during playback, creates a copy of your character (the engine's own place-at-me function, the code behind `player.placeatme`), turns its AI off so it stands where it is put, and moves it along the recorded path each frame. It is removed again (disabled and marked for delete) when playback stops, and re-created after each zone change. Checkbox to turn it off.
- New (experimental): bone posing. If the recording has bones for the player, the Editor writes them onto the copy's skeleton each frame. The game's animation system may overwrite them; the log line "Stand-in bones: N of M found on the copy" and what you see tell us. Checkbox to turn it off.
- Not used: `disable` on the copy (that hides the actor) and console commands (they crashed the game in 0.10). `EnableAI(false)` is used instead; the copy is disabled only at clean-up.
### 0.12
- Fixed: with "Auto-travel" unticked, the Editor still moved you at zone changes. Unticked now means plain camera playback: no travelling at all, no return.
- Fixed: the camera flying "out and out" across the world during a door/gate transition. The recording has no camera samples while the game loads, so the Editor drew a straight line between the view before the door and the view after it. It now holds the last view during such a gap and starts the travel at the beginning of the gap, then continues from the first view inside.
- Note: "return to where you started" returns you to wherever you were when Play was pressed. If an earlier test left you in the tavern, that is where you come back to.
### 0.11
- Fixed: the game crashed as soon as Play was pressed in 0.10. Travel ran console commands (`coc`/`cow`) through a script, and that call crashed inside the game. Travel now uses the game's own "center on cell" function (the code behind `coc`) with the recorded cell id, then places you at the recorded position. No console scripts are used any more.
- Needs the recording's `place` line to carry the cell id (`cq`, written by Recorder build 20 and newer). If the cell cannot be found, the Editor logs it and plays from where you stand.
### 0.10
- Fixed: recordings made with Recorder build 20+ still showed "no place information". The check that finds the `place` line compared one character too many and never matched. The Editor now finds it.
- New: zone changes during playback. The Editor reads every `place` line, keeps the ones where the recording moves to another interior or worldspace (not plain walking between outdoor cells), and when playback reaches one it pauses the recording, travels you there (`coc`/`cow` then moves you to the recorded spot), and resumes. This fixes the camera flying through the low-detail distant city/tavern when the recording went through a gate or door.
- Changed: Play from a slider position starts in the zone that was active at that time.
- Stop during a zone change waits for it, then returns you to where you started.
### 0.9
- Renamed: the project is now "Director Mode" (Recorder, Editor, Viewer). This mod is "Director Mode: Editor"; the file is `DirectorMode_Editor.dll` (was `DirectorEditor.dll`), the log is `SKSE\DirectorMode_Editor\DirectorMode_Editor.log`, the menu section is "Director Mode: Editor". Delete the old `DirectorEditor.dll`; the log warns if it is still there.
- New: a clear on-screen warning when a recording has no place information (made before Recorder build 20), explaining that the camera will fly to the recorded world position wherever you stand.
### 0.8
- New: auto-travel. Pressing "Play from camera" first takes you to the recorded place (interior `coc`, exterior `cow`, then moves you to the recorded spot), waits for the loading screen, then starts the camera. When playback ends or you press Stop, it takes you back to the place and position you started from. Checkbox to turn it off; "Cancel travel" button while it works.
- Removed: the manual "Go to recorded location" button (replaced by the above). Recordings without place data (made before Recorder build 20) simply play from where you stand, with a note.
- Needs Recorder build 20 or newer for the recording to carry its place.
### 0.7
- New: "Go to recorded location" button. Reads the `place` line written by Recorder build 20 and takes you to the recording's interior (`coc`) or exterior worldspace (`cow`) so the surroundings are loaded before playback. Recordings made before build 20 show a note instead.

### 0.6
- Fixed: camera playback flickered back to the original spot every other frame, and with the menu closed the game's own WASD free camera took over. While playback is on, the Editor now replaces the game's free-camera update with its own, so the recorded camera is the only thing moving the view. The helper thread from 0.3 is gone; the camera is written once per frame inside the game's own camera update.

### 0.5
- Fixed: `.dmz` files whose samples were stored as text lines (made by the Viewer from newer recordings) showed 0 camera samples; the camera is now read from those lines too.
- Changed: the camera is now written late in each frame (after the game's own free-camera update), because the free camera was pulling the view back. It also logs a line every 2 s while playing (tick count, wanted and actual camera position) to diagnose the camera freezing after the first jump.

### 0.4
- New: folder drop-down; the scan now includes all sub-folders of DirectorModeRecordings.
- Fixed: Load did nothing on recordings from Recorder builds 17+ (0 camera samples): the camera is now found even with extra `pz`/`fp` keys in front of it.
- New: reads the DMZ2 format written by Recorder build 19.

### 0.3
- Fixed: game froze on start. The camera update used to queue itself on the game's task list every time it ran; a separate helper thread now queues one update at a time, and only while playback is on.

### 0.2
- New: also reads `.jsonl` recordings, so the Recorder's files show up in the Editor with no conversion.
- Still: camera playback only; cuts, rigs, actors and bones not yet.

### 0.1 (first build; build files fixed: PCH.h added, CMake form copied from the Recorder)
- New: separate project, `.dmz` reader (port of the viewer's format), camera playback test.
- Not yet: cuts, camera rigs and adjustments from the viewer, actor and bone playback.
- Untested: written without being compiled; camera takeover may need fixes.

