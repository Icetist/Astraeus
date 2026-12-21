## Astraeus 2.10.0: The Clips Update

Hey everyone!

This is the biggest update yet. The game recorder was rebuilt from the ground up to be smooth, light and never lose a moment, the clip editor exports many times faster on the graphics card, and the screenshot editor got a proper Light panel. Weather, the calendar, lyrics and the shelf all got some love too. Enjoy!

### New Content

**Game clips**
- Rebuilt the recorder: every clip keeps a steady frame rate with no doubled or missing frames, and short clips stay in memory, so nothing is written to the disk while you play.
- Added easing off when your PC is struggling: the recording drops evenly to 30 fps, then a lower bitrate, and comes back once things calm down. It never stops the recording or leaves a gap. Turn on **Always full quality** on the Games page to keep it at full quality all the time.
- Game sound now follows the game from its launcher to the game itself, recovers when your sound device changes, and stays in time with the picture.
- More games are found automatically, and only real games are recorded.

**Clip editor**
- Exports, zooms, tall clips, moving and turned clips and small copies are now made on the graphics card: often 5 to 15 times faster.
- **Copy** now copies the clip exactly as you edited it on screen.
- Scrubbing and stepping frame by frame show the exact frame, and the timeline's pictures come from the graphics card.

**Screenshot editor**
- Added a **Light** panel with the everyday adjustments, plus six ready-made looks.
- Mark up right on the capture: it's copied before anything else.

**Music**
- Added word-by-word lyrics, plus pronunciation and a translation (Chinese only, as the source gives it) under each line where the song has them.

**Widgets**
- Weather now shows rain and feels-like, for the right place.
- Calendar shows **Next up** with a **Join** button for meetings.

### Quality of Life

- Saving a clip is much faster: about half a second instead of several.
- Saving shows a small mark instead of opening the whole panel.
- The clip studio reacts as you move, and no longer plays by itself when a clip opens. A switch beside the keys hint turns that back on.
- Clips are protected while they're being saved.
- The fullscreen player has volume and seeking, keeps the screen on, and keeps lyrics in time over Bluetooth.
- The shelf never stalls on a big picture, a slow disk or a missing drive.
- The long pill, the glass look and the Capture and Games pages are smoother and lighter on memory.
- **ytm-rs** is now recognized as a music player. Thanks @Pindi-Praneeth!

### Bug Fixes

- Fixed Wi-Fi showing as off or unknown on some PCs, for example with location access turned off or a second Wi-Fi adapter.
- Fixed the recorder sometimes falling back to the processor, or stalling at the start, on Intel graphics.
- Fixed the recorder sometimes picking up other apps' sound.
- Fixed a freeze when a saved copy finished while the clip timeline was still loading.
- Fixed the shelf losing cards in rare cases.

> [!NOTE]
> The executable is not code-signed yet, so Windows SmartScreen may show an "unknown publisher" warning the first time. Click **More info → Run anyway**.
