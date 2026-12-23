# What is different from Firestorm

Rekindled is Firestorm with a new engine underneath and a number of additions. This page lists the main differences from stock Firestorm 7.2.5; for everything not listed here, expect Firestorm.

- [Multi-threading](#multi-threading)
- [Renderer](#renderer)
- [Accessibility](#accessibility)
- [Building](#building)
- [Everyday use](#everyday-use)
- [Web media](#web-media)
- [Linux and keyboard input](#linux-and-keyboard-input)
- [Other fixes](#other-fixes)
- [Left out](#left-out)

## Multi-threading

Firestorm does most of the work of each frame on one thread. Rekindled spreads much more of it across your cores.

- **A render thread** records the drawing commands and sends them to the graphics card.
- **A shared pool of worker threads** takes on:
  - avatar animation: each avatar's pose is blended while the rest of the update carries on, and its bone matrices are built the same way
  - preparing the sun's shadows
  - parts of working out what is in view
  - rebuilding object geometry
  - deciding which textures to decode first
- **Shadow draw lists** are built in the background.
- **Graphics pipelines** are compiled off the main thread, and kept on disk for the next start.
- **File reading and writing** that used to hold up a frame happens on background threads.
- **Sound** runs on a thread of its own, with OpenAL Soft in place of FMOD.

## Renderer

- **Vulkan only.** The OpenGL drawing code is gone. A card needs Vulkan 1.3.
- **The graphics card does more of the work.** Geometry, materials and textures stay in tables on the card, textures are bindless, draws are indirect, and hidden objects are culled on the card.
- **New shaders**, written in GLSL 460, compiled to SPIR-V and cached.
- **Reversed depth**, for more depth precision in the distance.
- **Crowds:** rigged meshes that come out identical share one copy, rigged draws are merged, and hidden or far avatars update less often.
- **See-through surfaces** only look at the lamps near each pixel.
- **Textures:** optional BC7 compression to save video memory. It is filtered to guard against degradation: each texture is checked against its original, and one that would visibly suffer is left uncompressed.
- **Faster revisits:** decoded textures are cached on disk, so places you go back to load faster.
- **Texture animation** is worked out on the graphics card, and so are most particles.
- **Ray tracing** (optional, off by default, needs ray tracing hardware): sun shadows with soft edges, reflections and water.
- **Upscaling:** AMD FidelityFX FSR 3.1 (experimental). It runs on any supported card and works best on a dedicated one.
- **Optional realism**, all off by default, under Preferences > Graphics > Realism: skin softening and sheen, fabric sheen, contact shadows and fine occlusion.

## Accessibility

### Screen reading

The viewer draws its own interface, so a screen reader on its own sees one blank window. Rekindled does the talking, through NVDA or the Windows voice, and speech-dispatcher on Linux.

- Reads menus, pie menus, lists, inventory, chat, instant messages, alerts, selected text and what you type
- "Only read for" limits it to chat, notifications or the world around you; the voice speed can be changed
- Settings are in Preferences > Sound & Media > Screen reader

| Key | What it does |
|---|---|
| F9 | Speech on or off |
| F6 | Read recent chat again; press again to go further back |
| F7 | Say where you are |
| F11 | Say who is nearby |
| F12 | Stop speaking |
| `-` and `=` | Step through nearby people |
| Shift with `-` and `=` | Step through nearby objects that do something |
| Menu key, or Shift+F10 | Open the menu of the person or object you stopped on, or your own |

If you have saved key bindings of your own, give new keys their bindings in Preferences > Controls.

### Seeing and moving

- **Pie menus from the keyboard:** arrow keys, Enter, Backspace and Escape. The Menu key also opens the menu of a list row.
- **Auto-walk:** tap to start, tap to stop, with no key to hold down ([FIRE-36966](https://jira.firestormviewer.org/browse/FIRE-36966)). Give it a key in Preferences > Controls.
- **A slow mouse** still turns the camera at low Windows pointer speeds ([FIRE-32106](https://jira.firestormviewer.org/browse/FIRE-32106)).
- **The microphone turning off** can have its own sound ([FIRE-35480](https://jira.firestormviewer.org/browse/FIRE-35480)).
- **Instant sky changes** between parcels and regions, for people bothered by the fade or flash: Preferences > Firestorm > Extras ([FIRE-34227](https://jira.firestormviewer.org/browse/FIRE-34227)).
- **Payments out** are yellow instead of red on the dark skins, for colour blindness ([FIRE-35329](https://jira.firestormviewer.org/browse/FIRE-35329)).

## Building

- Undoing a resize made with "Stretch Textures" off puts the textures back.
- PBR materials stay in place when an object is scaled ([SL 5648](https://github.com/secondlife/viewer/issues/5648)), and planar align works on scaled and rotated PBR textures ([SL 5679](https://github.com/secondlife/viewer/issues/5679)).
- Linked objects can keep a mix of PBR materials and plain textures through editing.
- The texture picker says "Multiple textures" when it should ([SL 4223](https://github.com/secondlife/viewer/issues/4223)).
- Selection outlines cost much less on large selections, and no mesh outline is drawn over media you are using ([SL 5787](https://github.com/secondlife/viewer/issues/5787)).
- The snap grid has its own colour setting, and the number you are snapping to is easier to see ([FIRE-31887](https://jira.firestormviewer.org/browse/FIRE-31887)).
- Build > Options has three camera choices for moving an object: focus after the move, follow while moving, or recenter when the object leaves the view. On Linux the pointer can drift off the arrow while the camera follows.
- The object contents list keeps the keyboard when it refreshes ([FIRE-20050](https://jira.firestormviewer.org/browse/FIRE-20050)), and "Select reflection probes" is remembered ([FIRE-35258](https://jira.firestormviewer.org/browse/FIRE-35258)).

## Everyday use

- Two viewers can share one cache folder.
- No requests to Firestorm's servers: client tags, agent lists, grid list updates and the grid status query are switched off.

## Web media

- Web media, on prims and in viewer windows, runs at up to 120 frames a second.
- No web browsers are started in the background at login: the destinations, search and marketplace pages start when you open them.
- Each web browser runs with fewer helper processes, which saves some memory.
- On Linux, the media volume slider works, and typing into web pages and emulators gives the right keys.

## Linux and keyboard input

- **Linux:** file and folder dialogs through kdialog or zenity, which no longer freeze the viewer ([FIRE-36898](https://jira.firestormviewer.org/browse/FIRE-36898)); Japanese, Chinese and Korean fonts found ([FIRE-31673](https://jira.firestormviewer.org/browse/FIRE-31673)); keypad numbers with NumLock on ([FIRE-36450](https://jira.firestormviewer.org/browse/FIRE-36450)).
- **Windows input methods:** no lost or doubled text ([FIRE-34003](https://jira.firestormviewer.org/browse/FIRE-34003), [FIRE-36638](https://jira.firestormviewer.org/browse/FIRE-36638), [FIRE-37031](https://jira.firestormviewer.org/browse/FIRE-37031)), and the avatar can be moved while one is switched on ([FIRE-32658](https://jira.firestormviewer.org/browse/FIRE-32658), [FIRE-32743](https://jira.firestormviewer.org/browse/FIRE-32743)).

## Other fixes

- With voice off, opening the audio device settings no longer opens the microphone ([FIRE-34473](https://jira.firestormviewer.org/browse/FIRE-34473)).
- Script dialogs and text boxes are treated as untrusted, and untrusted links cannot change your block list ([SL 6731](https://github.com/secondlife/viewer/issues/6731)).
- Cut folders pasted while still selected no longer copy into each other ([FIRE-36118](https://jira.firestormviewer.org/browse/FIRE-36118)).
- The Outfits search finds outfits typed before the list was built ([FIRE-34199](https://jira.firestormviewer.org/browse/FIRE-34199)).
- Copy SLurl names the landmark's own region ([FIRE-36983](https://jira.firestormviewer.org/browse/FIRE-36983)).
- The start location is applied as soon as you pick it at login ([FIRE-37200](https://jira.firestormviewer.org/browse/FIRE-37200)).
- Local mesh files load from folders with non-English names and spaces ([FIRE-33787](https://jira.firestormviewer.org/browse/FIRE-33787)).
- Crashes fixed: oversized data in an object update ([FIRE-37003](https://jira.firestormviewer.org/browse/FIRE-37003), [FIRE-37011](https://jira.firestormviewer.org/browse/FIRE-37011)), a malformed attachment id ([FIRE-37020](https://jira.firestormviewer.org/browse/FIRE-37020)), and others from Linden Lab's tracker ([SL 6373](https://github.com/secondlife/viewer/issues/6373), [SL 6595](https://github.com/secondlife/viewer/issues/6595), [SL 6877](https://github.com/secondlife/viewer/issues/6877)).

## Left out

- **OpenGL.** There is no fallback renderer.
- **Frame generation.** Every frame you see is a real, rendered frame.
- **macOS.** Windows and Linux only.
- **Self-updating.** You download new releases from [sl-op.com/rekindled](https://sl-op.com/rekindled).
