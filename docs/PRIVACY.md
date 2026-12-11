# termulator — Privacy Policy

**Effective date:** 11 December 2026
**Applies to:** termulator for iOS and iPadOS (bundle ID `dev.isteeb.linuxkit`)
**Developer:** Steven Duzevich (`dev.isteeb.linuxkit`)

## Summary

termulator does not collect, store, transmit or share any personal data. It has no accounts, no analytics, no advertising, no telemetry and no tracking. Everything the app does happens on your device.

## What the app is

termulator is a terminal emulator that runs a complete Alpine Linux userland on your device. The Linux kernel interface is reimplemented in native code inside the app, and user-space programs run through an interpreter built into the app binary. It works fully offline.

## Data the app stores on your device

The app keeps its Linux filesystem (installed packages, your shell history, files you create, and settings such as font size and keyboard preferences) inside the app's own sandboxed container on your device. This data:

- never leaves your device except when **you** deliberately move it (for example, by running `scp` or `curl` inside the shell, or by using the Files app's share sheet);
- is not readable by the developer, who has no access to your device;
- is removed if you delete the app.

## Network access

The app itself makes no network requests of its own. Network access is used only when **you** run a command that needs it — for example `apk add` fetching a package from Alpine Linux's public repositories, or `ssh`/`curl` to a host you specify. Those connections go directly from your device to the destination you choose; the developer operates no servers and receives no information about them.

## Third-party services

None. The app does not integrate any analytics, advertising, crash-reporting or attribution SDKs. The only third-party code is open-source software shipped inside the app (iSH, ios-linuxkit, Alpine Linux, musl, BusyBox and their dependencies); none of it performs tracking. See the acknowledgements in the app for the full list and licenses.

## Permissions

The app does not request access to your contacts, camera, microphone, photos or health data. It uses the iOS clipboard only when you copy or paste text in the terminal, at your request.

**Location** is off by default. If you switch on **Location Diary** in the app's settings, the app reads your approximate position (to about three kilometres) so that it can stay active in the background while Linux keeps running, and it shows you the positions of the last five minutes. It keeps those entries in memory for five minutes and then discards them. It does not save them, look up addresses for them, or send them anywhere: location data never leaves your device. Switching Location Diary off stops all location updates.

## Children

The app does not collect data from anyone, including children, and is not directed at children.

## Changes

If this policy ever changes, the updated version will be published at this URL with a new effective date. The app will never begin collecting data without a clear, prominent disclosure and your consent.

## Contact

Questions about this policy: open an issue at <https://github.com/iSteeb/ios-linuxkit/issues> or email **steven@duz.ie**.

## Licence

termulator is free software, a fork of [iSH](https://github.com/ish-app/ish) (GNU GPL). Source code: <https://github.com/iSteeb/ios-linuxkit>.
