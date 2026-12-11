# ios-linuxkit 2.7.9 — 11 December 2026

## Changes

- **Location Diary** (Settings → Location Diary; off by default). iOS suspends
  the app soon after you leave it, which stops Linux and whatever it is
  running. With Location Diary on, the app stays active in the background by
  using location services, so builds, servers and sessions keep going while
  you use other apps. The diary lists the positions of the last five minutes.
  It keeps them in memory only: it never saves them or sends them anywhere,
  and Linux programs can read the latest position from `/dev/location`. Modes:
  off, until the app closes, or always while Linux is running.
- From 2.7.8: threads of one program run at the same time, system calls from
  several threads no longer queue behind each other, and large programs no
  longer translate their code over and over. A Go build is about twice as
  fast.

## Compatibility

Nothing changes until you switch Location Diary on, and switching it off
stops all location updates. The app asks for location access "While Using
the App", never "Always". It is the same mechanism rootshell and Blink use
to stay active in the background.

## Known limitations

- There is no Live Activity yet. rootshell pairs its diary with a lock-screen
  and Dynamic Island view; that needs a widget extension and is not in this
  build.
- With Location Diary on the app uses more battery, and iOS shows its
  location indicator.
- App Review can object to background location in an app whose main purpose
  is something else. The feature is optional and off by default.
- Validated on ARM64 Linux and by a syntax check against the iOS APIs, not on
  a physical device. Please check: switch Location Diary on and allow
  location, start a long build such as `go build ./...`, switch to another app
  for five minutes and come back. The build should have progressed and the
  diary should list entries. Then switch it off and check that the location
  indicator goes away.
- Memory management is still serialised per program, so a thread that
  constantly maps and unmaps memory can still slow its program's other
  threads.
