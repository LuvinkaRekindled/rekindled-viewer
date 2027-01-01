# Changelog

Changes in each release of Rekindled Viewer, newest first.

## 1.0.0.1611

- Avatars no longer stay invisible after sitting on something out of range and coming back ([FIRE-22371](https://jira.firestormviewer.org/browse/FIRE-22371)).
- The nearby list shows the distance and the seated mark for someone sitting out of range.
- Camera zoom uses an avatar's reported position when the viewer has no accurate one of its own, from any menu. It is unavailable when their height is unknown.
- Freeze, unfreeze and eject add a line to nearby chat naming who, with a link to their profile.
- Teleport offers to a place rated above your setting: "Change and Continue" now works.
- Places shows a region's maturity rating even when your setting is below it.

## 1.0.0.1604

- Windows: newer WebRTC voice library, the same version the Linux build uses.
- Linux: fixed file ownership and permissions in the package, and `rekindled-debug` now runs.
